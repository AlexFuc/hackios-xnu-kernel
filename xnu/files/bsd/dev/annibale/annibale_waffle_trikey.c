/*
 * OnePlus 12 (waffle, SM8650): the alert slider ("tri-state key"), boot-arg trikey=N.
 *
 * The slider moves a magnet past two MagnaChip MXM1120 hall sensors on the I2C hub's SE8
 * (qupv3_i2c_geni_se@9c0000/i2c@9a0000, 400 kHz): "oplus,hall-mxm1120,down" at 0x0c and
 * "oplus,hall-mxm1120,up" at 0x0d. Their supplies are RPMh's ldob2 (pm_humu_l2, 3.0 V, vdd) and
 * ldob1 (pm_humu_l1, 1.8 V, vio); their interrupt lines are gpio99 (down) and gpio112 (up), not used
 * here: this driver polls. The bus's pins, gpio206 (SDA) and gpio207 (SCL), are driven as open-drain
 * GPIOs by software, as annibale_audio_amp.c drives the K90's amplifier bus; the hub's GENI engine
 * is left alone.
 *
 * Register use follows OnePlus's hall_mxm1120_up.c / _down.c (OnePlusOSS sm8650, vendor/oplus/kernel/
 * device_info/tri_state_key/hall_ic): soft reset (0x07 = 1), device id 0x09 = 0x9c, interrupts off
 * (0x01 = 0), 80 Hz, 10 bits, measuring (0x08 = 0x41); the field is 0x10..0x12 (ST1 bit 0 ready, then
 * the low byte and the high byte, bit 7 the sign, bit 6 the ninth bit).
 *
 * Position: the difference up - down. This phone's factory calibration (/proc/tristatekey/
 * hall_data_calib under ColorOS, 2026-12-17) is down/up 49/158 at the top, 96/104 in the middle,
 * 143/56 at the bottom: differences 109, 8 and -87 (oplus_tri_key.c: diff = dhall_data1 - dhall_data0,
 * data1 the up sensor; ColorOS said tri_state 1 with hall_data "52, 152", and run 20 read up 152,
 * down 51 with the slider untouched). The nearest of the three wins, with
 * trikey_c1/c2/c3 (the three differences plus 1000) to give another phone's.
 * OnePlus's numbering: 1 top (silent), 2 middle (vibrate), 3 bottom (ring).
 *
 *   1  reads only: the pins' TLMM configuration and levels, the supplies' RPMh addresses
 *   2  supplies on (RPMh votes for ldob1 and ldob2), the pins to open-drain GPIOs, then each
 *      sensor's device id
 *   3  each sensor reset and set measuring, then a thread_call timer polls both adaptively
 *      (50 ms for 2 s after boot or any transition, smoothly backing off to 450 ms when idle);
 *      changes go to the log and to sysctl kern.annibale.tri_state (0 not known, 1..3)
 *
 * Each settled change also goes to the input queue (/dev/annibale-touch) as ANNIBALE_BUTTON_DOWN of
 * ANNIBALE_BUTTON_ALERT_SLIDER with the position in x; the input service turns it into iOS's silent mode
 * (top: silent, no haptics; middle: silent with haptics; bottom: ring). Older input services drop it.
 */

#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/annibale_audio.h>
#include <sys/annibale_input.h>
#include <sys/annibale_rpmh.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

void annibale_waffle_trikey_init(void);
void annibale_waffle_trikey_quiesce(void);

#define TLMM_PHYS               0x0f100000UL
#define TLMM_SIZE               0x00150000UL
#define PIN_SDA                 206u
#define PIN_SCL                 207u
#define PIN_IRQ_DOWN            99u
#define PIN_IRQ_UP              112u
#define GPIO_CFG(p)             (tlmm + 0x1000UL * (p))
#define GPIO_IO(p)              (tlmm + 0x1000UL * (p) + 4UL)

#define ADDR_DOWN               0x0cu
#define ADDR_UP                 0x0du

#define M1120_REG_INTSRS        0x01u
#define M1120_REG_SRST          0x07u
#define M1120_REG_OPF           0x08u
#define M1120_REG_DID           0x09u
#define M1120_REG_ST1           0x10u
#define M1120_DID               0x9cu
#define M1120_OPF_MEASURE       0x41u           /* 80 Hz, 10 bits, HSSON */

#define TRIKEY_POLL_FAST_MS     50u             /* crisp 50 ms poll after boot or movement */
#define TRIKEY_POLL_IDLE_MS     450u            /* idle steady-state poll (~4.5x fewer wakeups than 100 ms) */
#define TRIKEY_FAST_WINDOW_MS   2000u           /* hold fast polling for 2 s after boot or state change */
#define TRIKEY_BACKOFF_STEP_MS  50u             /* smooth linear ramp from 50 ms to 450 ms once idle */

static vm_offset_t tlmm;
static uint32_t trikey_step;
/* Real-device verified on OnePlus 12 (R33): physical bottom (ring) reads up=154 down=52 (diff=+102). */
static int32_t trikey_center[3] = { -87, 8, 109 };
static int trikey_state;                        /* sysctl: 0 not known, 1 top, 2 middle, 3 bottom */
static const char *const trikey_names[4] = { "not known", "top (silent)", "middle (vibrate)", "bottom (ring)" };

static thread_call_t trikey_poll_call;
static volatile bool trikey_quiesced;
static uint32_t trikey_reads, trikey_failed, trikey_changes;
static int trikey_candidate, trikey_seen;
static uint32_t trikey_poll_ms = TRIKEY_POLL_FAST_MS;
static uint64_t trikey_fast_until;

SYSCTL_DECL(_kern_annibale);
SYSCTL_INT(_kern_annibale, OID_AUTO, tri_state, CTLFLAG_RD | CTLFLAG_LOCKED, &trikey_state, 0,
    "the alert slider: 0 not known, 1 top (silent), 2 middle (vibrate), 3 bottom (ring)");

/* ---- open-drain software I2C on gpio206/207 (annibale_audio_amp.c's, with these pins) -------------- */

static inline uint32_t
tlmm_rd(vm_offset_t reg)
{
	return *(volatile uint32_t *)reg;
}

static inline void
tlmm_wr(vm_offset_t reg, uint32_t val)
{
	*(volatile uint32_t *)reg = val;
	__builtin_arm_dsb(0xf);
}

/* function 0 (GPIO), pull-up, input: the line floats high */
static uint32_t
od_input_cfg(unsigned pin)
{
	uint32_t cfg = tlmm_rd(GPIO_CFG(pin));

	cfg = (cfg & ~0x3ffu) | 3u;
	if (cfg & (1u << 11)) {
		cfg |= (1u << 12);
	}
	return cfg;
}

/* output enabled, 6 mA, the output latch at 0: the line is pulled low */
static uint32_t
od_low_cfg(unsigned pin)
{
	return (od_input_cfg(pin) & ~0x1c0u) | (1u << 9) | (2u << 6);
}

static bool
gpio_in(unsigned pin)
{
	return (tlmm_rd(GPIO_IO(pin)) & 1u) != 0;
}

static void
i2c_delay(void)
{
	delay_for_interval(4, NSEC_PER_USEC);
}

static bool
i2c_scl_high(void)
{
	tlmm_wr(GPIO_CFG(PIN_SCL), od_input_cfg(PIN_SCL));
	for (unsigned i = 0; i < 250; i++) {
		if (gpio_in(PIN_SCL)) {
			i2c_delay();
			return true;
		}
		delay_for_interval(1, NSEC_PER_USEC);
	}
	return gpio_in(PIN_SCL);
}

static void
i2c_scl_low(void)
{
	tlmm_wr(GPIO_IO(PIN_SCL), 0);
	tlmm_wr(GPIO_CFG(PIN_SCL), od_low_cfg(PIN_SCL));
	i2c_delay();
}

static void
i2c_sda_set(bool high)
{
	if (high) {
		tlmm_wr(GPIO_CFG(PIN_SDA), od_input_cfg(PIN_SDA));
	} else {
		tlmm_wr(GPIO_IO(PIN_SDA), 0);
		tlmm_wr(GPIO_CFG(PIN_SDA), od_low_cfg(PIN_SDA));
	}
}

static bool
i2c_bus_recover_and_check(void)
{
	i2c_sda_set(true);
	(void)i2c_scl_high();
	i2c_delay();
	if (gpio_in(PIN_SDA) && gpio_in(PIN_SCL)) {
		return true;
	}
	for (unsigned i = 0; i < 9; i++) {
		i2c_scl_low();
		i2c_sda_set(true);
		(void)i2c_scl_high();
		if (gpio_in(PIN_SDA)) {
			break;
		}
	}
	i2c_sda_set(false);
	i2c_delay();
	(void)i2c_scl_high();
	i2c_sda_set(true);
	i2c_delay();
	return gpio_in(PIN_SDA) && gpio_in(PIN_SCL);
}

static bool
i2c_start(void)
{
	i2c_sda_set(true);
	if (!i2c_scl_high() || !gpio_in(PIN_SDA)) {
		return false;
	}
	i2c_sda_set(false);
	i2c_delay();
	i2c_scl_low();
	return true;
}

static bool
i2c_stop(void)
{
	bool clocked;

	i2c_sda_set(false);
	i2c_delay();
	clocked = i2c_scl_high();
	i2c_sda_set(true);
	i2c_delay();
	return clocked;
}

static bool
i2c_write_byte(uint8_t byte)
{
	bool ack;

	for (int bit = 7; bit >= 0; bit--) {
		i2c_sda_set(((byte >> bit) & 1) != 0);
		i2c_delay();
		if (!i2c_scl_high()) {
			i2c_scl_low();
			return false;
		}
		i2c_scl_low();
	}
	i2c_sda_set(true);
	i2c_delay();
	if (!i2c_scl_high()) {
		i2c_scl_low();
		return false;
	}
	ack = !gpio_in(PIN_SDA);
	i2c_scl_low();
	return ack;
}

static bool
i2c_read_byte(bool send_ack, uint8_t *value)
{
	uint8_t byte = 0;
	bool clocked;

	i2c_sda_set(true);
	for (int bit = 7; bit >= 0; bit--) {
		i2c_delay();
		if (!i2c_scl_high()) {
			i2c_scl_low();
			return false;
		}
		if (gpio_in(PIN_SDA)) {
			byte |= (uint8_t)(1u << bit);
		}
		i2c_scl_low();
	}
	i2c_sda_set(!send_ack);
	i2c_delay();
	clocked = i2c_scl_high();
	i2c_scl_low();
	i2c_sda_set(true);
	if (!clocked) {
		return false;
	}
	*value = byte;
	return true;
}

/* one transfer: write wlen bytes, then (repeated start) read rlen bytes; only this driver's thread calls it */
static bool
trikey_xfer(uint8_t addr, const uint8_t *wbuf, size_t wlen, uint8_t *rbuf, size_t rlen)
{
	bool ok;

	if (!i2c_start()) {
		return false;
	}
	ok = true;
	if (wlen > 0 || rlen == 0) {
		ok = i2c_write_byte((uint8_t)(addr << 1));
		for (size_t i = 0; ok && i < wlen; i++) {
			ok = i2c_write_byte(wbuf[i]);
		}
		if (ok && rlen > 0 && !i2c_start()) {
			ok = false;
		}
	}
	if (ok && rlen > 0) {
		ok = i2c_write_byte((uint8_t)((addr << 1) | 1u));
		for (size_t i = 0; ok && i < rlen; i++) {
			ok = i2c_read_byte(i + 1 < rlen, &rbuf[i]);
		}
	}
	return i2c_stop() && ok;
}

static bool
m1120_write(uint8_t addr, uint8_t reg, uint8_t value)
{
	uint8_t w[2] = { reg, value };

	return trikey_xfer(addr, w, 2, NULL, 0);
}

static bool
m1120_read(uint8_t addr, uint8_t reg, uint8_t *buf, size_t len)
{
	return trikey_xfer(addr, &reg, 1, buf, len);
}

/* 10-bit field: low byte, high byte with the ninth bit at 6 and the sign at 7 (hall_mxm1120_up.c) */
static bool
m1120_field(uint8_t addr, int32_t *field)
{
	uint8_t b[3];

	if (!m1120_read(addr, M1120_REG_ST1, b, 3) || !(b[0] & 1u)) {
		return false;
	}
	*field = (int32_t)((((uint32_t)(b[2] & 0x40u) >> 6) << 8) | b[1]);
	if (b[2] & 0x80u) {
		*field -= 0x200;
	}
	return true;
}

/* ---- the steps -------------------------------------------------------------------------------------- */

static void
trikey_pin(const char *what, unsigned pin)
{
	uint32_t cfg = tlmm_rd(GPIO_CFG(pin)), io = tlmm_rd(GPIO_IO(pin));

	printf("trikey: 1: gpio%u (%s): cfg %#x (function %u, pull %u, %s), level %u\n", pin, what, cfg, (cfg >> 2) & 0xfu,
	    cfg & 3u, (cfg & (1u << 9)) ? "output" : "input", io & 1u);
}

static bool
trikey_step_look(void)
{
	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	if (tlmm == 0) {
		printf("trikey: 1: cannot map the TLMM\n");
		return false;
	}
	trikey_pin("SDA", PIN_SDA);
	trikey_pin("SCL", PIN_SCL);
	trikey_pin("down sensor's interrupt", PIN_IRQ_DOWN);
	trikey_pin("up sensor's interrupt", PIN_IRQ_UP);
	printf("trikey: 1: RPMh: ldob1 (vio, 1.8 V) at %#x, ldob2 (vdd, 3.0 V) at %#x\n",
	    annibale_cmd_db_lookup("ldob1", NULL, NULL), annibale_cmd_db_lookup("ldob2", NULL, NULL));
	return true;
}

static bool
trikey_step_ids(void)
{
	static const uint8_t addrs[2] = { ADDR_DOWN, ADDR_UP };
	bool vio, vdd, all = true;

	vio = annibale_rpmh_regulator("ldob1", 1800u, true, ANNIBALE_RPMH_MODE_HPM);
	vdd = annibale_rpmh_regulator("ldob2", 3000u, true, ANNIBALE_RPMH_MODE_HPM);
	printf("trikey: 2: votes: ldob1 1.8 V %s, ldob2 3.0 V %s\n", vio ? "sent" : "FAILED", vdd ? "sent" : "FAILED");
	if (!vio || !vdd) {
		return false;
	}
	delay_for_interval(10, NSEC_PER_MSEC);  /* the sensors' power-on */
	tlmm_wr(GPIO_IO(PIN_SDA), 0);
	tlmm_wr(GPIO_IO(PIN_SCL), 0);
	tlmm_wr(GPIO_CFG(PIN_SDA), od_input_cfg(PIN_SDA));
	tlmm_wr(GPIO_CFG(PIN_SCL), od_input_cfg(PIN_SCL));
	if (!i2c_bus_recover_and_check()) {
		printf("trikey: 2: the bus stays low (SDA %u, SCL %u): no pull-up, or a sensor holds it\n",
		    gpio_in(PIN_SDA), gpio_in(PIN_SCL));
		return false;
	}
	for (unsigned i = 0; i < 2; i++) {
		uint8_t id = 0;
		bool ok = m1120_read(addrs[i], M1120_REG_DID, &id, 1);

		printf("trikey: 2: sensor at %#x (%s): %s, id %#x%s\n", addrs[i], i ? "up" : "down", ok ? "answers" : "NO ANSWER",
		    id, ok && id == M1120_DID ? " (MXM1120)" : "");
		all = all && ok && id == M1120_DID;
	}
	return all;
}

static int
trikey_position(int32_t diff)
{
	int best = 0;
	int32_t best_distance = 0x7fffffff;

	for (int i = 0; i < 3; i++) {
		int32_t d = diff > trikey_center[i] ? diff - trikey_center[i] : trikey_center[i] - diff;

		if (d < best_distance) {
			best_distance = d;
			best = i + 1;
		}
	}
	return best;
}

static void
trikey_arm_fast_window(void)
{
	trikey_poll_ms = TRIKEY_POLL_FAST_MS;
	clock_interval_to_deadline(TRIKEY_FAST_WINDOW_MS, NSEC_PER_MSEC, &trikey_fast_until);
}

static void
trikey_poll_tick(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	int32_t up, down;
	bool active = false;

	if (__atomic_load_n(&trikey_quiesced, __ATOMIC_ACQUIRE)) {
		return;
	}

	trikey_reads++;
	if (!m1120_field(ADDR_UP, &up) || !m1120_field(ADDR_DOWN, &down)) {
		/* An unknown observation interrupts confirmation; keep the committed position. */
		trikey_seen = 0;
		if (++trikey_failed <= 5 || (trikey_failed % 600) == 0) {
			printf("trikey: a read failed (%u of %u)\n", trikey_failed, trikey_reads);
		}
		if (trikey_failed % 10 == 0) {
			(void)i2c_bus_recover_and_check();
		}
	} else {
		int position = trikey_position(up - down);

		/* two looks in a row before a change counts: the magnet passes the middle on its way */
		if (position == trikey_candidate) {
			trikey_seen++;
		} else {
			trikey_candidate = position;
			trikey_seen = 1;
		}
		if (position != trikey_state) {
			/* Any unsettled movement immediately restores 50 ms polling so confirmation lands fast. */
			active = true;
		}
		if (trikey_seen == 2 && position != trikey_state) {
			/* a move, not the first reading: a click, as an iPhone's switch gives (iOS plays none for it here) */
			if (trikey_state != 0) {
				annibale_haptic_click(6);
			}
			trikey_changes++;
			printf("trikey: %s (up %d, down %d, difference %d); change %u\n", trikey_names[position], up, down,
			    up - down, trikey_changes);
			trikey_state = position;
			/* to iOS (input26): the slider's place in x, 1 top .. 3 bottom; buttons with no record are ignored there */
			annibale_touch_post(ANNIBALE_BUTTON_DOWN, ANNIBALE_BUTTON_ALERT_SLIDER, (uint32_t)position, 0);
			active = true;
		}
	}

	if (active) {
		trikey_arm_fast_window();
	} else if (mach_absolute_time() < trikey_fast_until) {
		trikey_poll_ms = TRIKEY_POLL_FAST_MS;
	} else if (trikey_poll_ms + TRIKEY_BACKOFF_STEP_MS < TRIKEY_POLL_IDLE_MS) {
		trikey_poll_ms += TRIKEY_BACKOFF_STEP_MS;
	} else {
		trikey_poll_ms = TRIKEY_POLL_IDLE_MS;
	}

	if (trikey_reads % 1200 == 0) {
		printf("trikey: so far %u reads of both sensors, %u failed, %u changes, poll %u ms; now %s\n",
		    trikey_reads, trikey_failed, trikey_changes, trikey_poll_ms, trikey_names[trikey_state]);
	}

	if (!__atomic_load_n(&trikey_quiesced, __ATOMIC_SEQ_CST) && trikey_poll_call != NULL) {
		uint64_t deadline = 0;

		clock_interval_to_deadline(trikey_poll_ms, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(trikey_poll_call, deadline);
		if (__atomic_load_n(&trikey_quiesced, __ATOMIC_SEQ_CST)) {
			(void)thread_call_cancel(trikey_poll_call);
		}
	}
}

void
annibale_waffle_trikey_quiesce(void)
{
	__atomic_store_n(&trikey_quiesced, true, __ATOMIC_SEQ_CST);
	if (trikey_poll_call != NULL) {
		(void)thread_call_cancel(trikey_poll_call);
	}
}

static bool
trikey_step_measure(void)
{
	static const uint8_t addrs[2] = { ADDR_DOWN, ADDR_UP };

	for (unsigned i = 0; i < 2; i++) {
		if (!m1120_write(addrs[i], M1120_REG_SRST, 1u)) {
			printf("trikey: 3: sensor %#x: the reset is not taken\n", addrs[i]);
			return false;
		}
	}
	delay_for_interval(20, NSEC_PER_MSEC);
	for (unsigned i = 0; i < 2; i++) {
		uint8_t opf = 0;

		if (!m1120_write(addrs[i], M1120_REG_INTSRS, 0u) || !m1120_write(addrs[i], M1120_REG_OPF, M1120_OPF_MEASURE) ||
		    !m1120_read(addrs[i], M1120_REG_OPF, &opf, 1)) {
			printf("trikey: 3: sensor %#x: setting it up failed\n", addrs[i]);
			return false;
		}
		printf("trikey: 3: sensor %#x measuring (opf %#x)\n", addrs[i], opf);
	}
	delay_for_interval(50, NSEC_PER_MSEC);
	if (trikey_poll_call == NULL) {
		trikey_poll_call = thread_call_allocate(trikey_poll_tick, NULL);
	}
	if (trikey_poll_call == NULL) {
		printf("trikey: 3: no poll timer\n");
		return false;
	}
	trikey_reads = 0;
	trikey_failed = 0;
	trikey_changes = 0;
	trikey_candidate = 0;
	trikey_seen = 0;
	__atomic_store_n(&trikey_quiesced, false, __ATOMIC_RELEASE);
	trikey_arm_fast_window();
	thread_call_enter(trikey_poll_call);
	printf("trikey: 3: adaptive polling %u..%u ms (fast window %u ms); centres %d %d %d\n",
	    TRIKEY_POLL_FAST_MS, TRIKEY_POLL_IDLE_MS, TRIKEY_FAST_WINDOW_MS,
	    trikey_center[0], trikey_center[1], trikey_center[2]);
	return true;
}

void
annibale_waffle_trikey_init(void)
{
	static bool (*const each[3])(void) = { trikey_step_look, trikey_step_ids, trikey_step_measure };
	uint32_t asked = 0;

	if (!annibale_platform_is_waffle() || !PE_parse_boot_argn("trikey", &asked, sizeof(asked)) || asked == 0) {
		return;
	}
	for (int i = 0; i < 3; i++) {
		char name[12];
		uint32_t value;

		snprintf(name, sizeof(name), "trikey_c%d", i + 1);
		if (PE_parse_boot_argn(name, &value, sizeof(value))) {
			trikey_center[i] = (int32_t)value - 1000;
		}
	}
	if (asked > 3) {
		asked = 3;
	}
	printf("trikey: the alert slider (two MXM1120 on gpio206/207): steps 1..%u\n", asked);
	for (trikey_step = 1; trikey_step <= asked; trikey_step++) {
		if (!each[trikey_step - 1]()) {
			printf("trikey: step %u stopped the sequence\n", trikey_step);
			return;
		}
	}
}
