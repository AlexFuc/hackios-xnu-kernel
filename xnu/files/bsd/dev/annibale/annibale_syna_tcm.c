/*
 * The touch screen of the OnePlus 12 (waffle, SM8650): a Synaptics S3910 speaking TouchComm version 1, on
 * the SPI bus of serial engine "qup1_se4" (spi@a90000), as a source of touches for /dev/annibale-touch
 * (sys/annibale_input.h). Started from annibale_input_init() on waffle only, and only with boot-arg
 * touchscreen=1.
 *
 * Bus, pins, supplies and clocks are those of annibale_goodix.c (annibale_touch_bus_private.h), with the
 * OnePlus 12's constants (TOUCH_BUS_WAFFLE):
 *   power    I/O supply L4B ("ldob4", 1.8 V) through RPMh; analog supply behind gpio108; reset gpio161;
 *            the chip's interrupt line gpio162, low while a message waits
 *   clocks   gcc_qupv3_wrap1_s4_clk by vote (bit 26 of 0x52008) and the wrap's AHB clocks
 *   SPI      the serial engine in FIFO mode, polled, mode 0; the pins by hand if the engine cannot be used
 *   chip     after reset it sends its identify packet (application firmware, mode 1); then application
 *            info (the coordinate range), the touch report layout (command 0x25), and touch reports
 *
 * The chip is left in the mode it starts in, where it computes finger positions itself ("LBP"). ColorOS
 * switches it to streaming raw frames for its own algorithm (dynamic config 0x11 = 1); that is never sent
 * here, and with touch_lbp=1 (the default) 0x11 = 2 is written once to make sure of it.
 *
 * Boot-args: touchscreen=1 to start; touch_hv_steps=1..5 to stop after the command database, GPIO state,
 * supplies, clocks, or (5, the default) go all the way; touch_spi_hz=N (default 8 MHz, at most 19.2 MHz,
 * the device tree's 19 MHz); touch_flip=1/2 to mirror; touch_poll_us=N; touch_lbp=0 to skip the mode write.
 *
 * Sources for the protocol: OnePlusOSS android_kernel_modules_and_devicetree_oneplus_sm8650, branch
 * oneplus/sm8650_b_16.0.0_oneplus12, vendor/oplus/kernel/tp/hbp (GPL; read for the protocol only).
 * Bus constants: Linux gcc-sm8650.c, pinctrl-sm8650.c, sm8650.dtsi and the phone's own device tree.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/annibale_rpmh.h>
#include <sys/annibale_input.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void annibale_display_power_register_wake(void (*cb)(bool on));
extern event_t annibale_display_power_event(void);

#define TOUCH_BUS_WAFFLE        1
#define TOUCH_BUS_NAME          "syna-tcm"
#include "annibale_touch_bus_private.h"
#include "annibale_syna_tcm_proto.h"

#define SYNA_FRAME_MAX          2048u           /* the vendor driver's largest single read */
#define SYNA_FIRST_READ         64u             /* header and a short report in one transfer */

static uint8_t tx_ff[SYNA_FRAME_MAX + 8], rx_buf[SYNA_FRAME_MAX + 8], message[SYNA_FRAME_MAX + 8];
static uint8_t touch_config[512];
static uint32_t touch_config_length, first_read = SYNA_FIRST_READ;
static struct syna_identify ident;
static struct syna_app_info app;
static uint32_t max_x = 14400, max_y = 31680;   /* replaced by the chip's application info */
static uint32_t flip;
static uint32_t touch_short_spi;                /* opt-in until the bounded one-CS read is checked on PJD110 */
static uint32_t touch_sleep;                    /* boot-arg touch_sleep=1: deep sleep S3910 while display is off */
static bool syna_quiescing;
static bool syna_deep_sleeping;
static bool syna_sleep_tried;                   /* attempted deep sleep once during the current screen-off cycle */
static bool syna_sleep_unsupported;             /* permanent latch when ENTER_DEEP_SLEEP returns NOT_IMPLEMENTED / CMD_FAILED */
static uint32_t syna_sleep_count;
static uint32_t syna_sleep_fail_logs;

static struct {
	uint32_t messages, reports, fingers, bad, idle, last_x, last_y;
} seen;

/* how long setup commands may take to answer: the vendor driver's CMD_RESPONSE_TIMEOUT_MS */
#define SYNA_ANSWER_MS 3000

/* ---- messages ---------------------------------------------------------------------------------- */

/* One read of `length` bytes, sending 0xff as the vendor's bus layer does. */
static bool
syna_xfer_read(uint8_t *into, uint32_t length)
{
	return spi_transfer(tx_ff, into, length);
}

/*
 * Reads one message into message[] (header included) and returns its code and payload length; false on a
 * bus error or a missing marker. A long message is completed by a continued read: [a5][03] then the rest.
 */
/* A read that was not a message: counted, and the first ones shown (the chip's bytes say what went wrong). */
static void
syna_bad(const char *what, const uint8_t *b)
{
	static unsigned shown;

	seen.bad++;
	if (shown < 12) {
		shown++;
		printf(TOUCH_BUS_NAME ": bad %s (first read %u bytes): %02x %02x %02x %02x %02x %02x %02x %02x\n", what, first_read,
		    b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
	}
}

static bool
syna_read_message(uint8_t *code, uint32_t *length)
{
	uint32_t have, remaining;

	if (!syna_xfer_read(rx_buf, first_read) || !syna_header(rx_buf, code, length)) {
		syna_bad("read", rx_buf);
		return false;
	}
	if (*length + SYNA_HEADER + 1 > SYNA_FRAME_MAX) {
		seen.bad++;
		return false;
	}
	have = first_read - SYNA_HEADER;
	memcpy(message, rx_buf, SYNA_HEADER + (*length < have ? *length : have));
	if (*length > have) {
		remaining = *length - have;
		/* the rest, its end-of-message byte, and room for a CRC and status byte if the chip appends them */
		uint32_t chunk = remaining + 1 + 3;

		if (!syna_xfer_read(rx_buf, chunk + 2) || rx_buf[0] != SYNA_MARKER || rx_buf[1] != SYNA_STATUS_CONTINUED_READ) {
			syna_bad("continued read", rx_buf);
			return false;
		}
		memcpy(message + first_read, rx_buf + 2, remaining);
	}
	seen.messages++;
	if (*code == SYNA_STATUS_IDLE && *length == 0) {
		seen.idle++;
	}
	return true;
}

/* Runtime reports only. On GPIO SPI the length can be known while CS is
 * still asserted: never split a message across a separate continued-read
 * transaction. Keep the vendor's legacy transaction for setup and GENI. */
static bool
syna_gpio_report(uint8_t *buf, uint32_t limit, uint8_t *code, uint32_t *length)
{
	uint32_t stop = SYNA_HEADER;
	bool ok = false;

	if (limit < SYNA_HEADER + 1) return false;
	gpio_set(PIN_CS, false);
	gpio_set(bitbang_out, true); /* the read dummy byte is always 0xff */
	for (uint32_t i = 0; i < stop; ++i) {
		uint8_t byte = 0;
		for (unsigned bit = 0; bit < 8; ++bit) {
			gpio_set(PIN_CLK, true);
			byte = (uint8_t)(byte << 1 | gpio_get(bitbang_in));
			gpio_set(PIN_CLK, false);
		}
		buf[i] = byte;
		if (i == 0 && byte != SYNA_MARKER) break;
		if (i + 1 == SYNA_HEADER) {
			if (!syna_header(buf, code, length) || *length > limit - SYNA_HEADER - 1u) break;
			/* Padding plus up to three optional trailer bytes (same
			 * allowance as the normal report/continued-read path). */
			stop = SYNA_HEADER + *length + 1u;
			if (limit - stop >= 3u) stop += 3u;
			ok = true;
		}
	}
	gpio_set(PIN_CS, true);
	return ok;
}

static bool
syna_poll_read(uint8_t *code, uint32_t *length)
{
	if (touch_short_spi != 1 || spi_transfer != bitbang_transfer) return syna_read_message(code, length);
	if (!syna_gpio_report(message, SYNA_FRAME_MAX, code, length)) {
		seen.bad++;
		return false;
	}
	seen.messages++;
	if (*code == SYNA_STATUS_IDLE && *length == 0) seen.idle++;
	return true;
}

static void syna_handle_report(uint8_t code, const uint8_t *payload, uint32_t length);

/*
 * Sends a command and waits up to timeout_ms for its answer (a status below 0x10); reports that arrive
 * meanwhile are handled as usual. Returns the status, or -1 for none; the payload is left in message[].
 */
static int
syna_command_wait(uint8_t command, const uint8_t *payload, uint32_t payload_length, uint32_t *answer_length,
    uint32_t timeout_ms)
{
	static uint8_t out[3 + 16];
	uint64_t deadline, start, took_long;
	uint32_t quiet = 0;

	if (payload_length > sizeof(out) - 3) {
		return -1;
	}
	if (!spi_transfer(out, rx_buf, syna_command(out, command, payload, payload_length))) {
		return -1;
	}
	nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &took_long);
	clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &deadline);
	start = mach_absolute_time();
	sleep_us(1000);
	while (mach_absolute_time() < deadline) {
		uint8_t code;
		uint32_t length;
		bool polled = false;

		/*
		 * The interrupt line says when a message waits; the vendor driver does not rely on it for
		 * answers and reads every 20 ms anyway (CMD_RESPONSE_POLLING_DELAY_MS), so do the same.
		 */
		if (gpio_get(PIN_INT)) {
			if (++quiet < 40) {
				sleep_us(500);
				continue;
			}
			polled = true;
		}
		quiet = 0;
		if (!syna_read_message(&code, &length)) {
			sleep_us(1000);
			continue;
		}
		if (code == SYNA_STATUS_IDLE || code == SYNA_STATUS_CONTINUED_READ) {
			continue;
		}
		if (code >= SYNA_REPORT_IDENTIFY) {
			if ((command == SYNA_CMD_RESET || command == SYNA_CMD_IDENTIFY) && code == SYNA_REPORT_IDENTIFY) {
				*answer_length = length;
				return SYNA_STATUS_OK;
			}
			syna_handle_report(code, message + SYNA_HEADER, length);
			continue;
		}
		*answer_length = length;
		if (polled || mach_absolute_time() - start > took_long) {
			uint64_t ns;

			absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
			printf(TOUCH_BUS_NAME ": command %#x answered %#x after %llu ms%s\n", command, code, ns / 1000000ull,
			    polled ? ", found by polling with the interrupt line high" : "");
		}
		return code;
	}
	printf(TOUCH_BUS_NAME ": command %#x: no answer in %u ms (interrupt line %s)\n", command, timeout_ms,
	    gpio_get(PIN_INT) ? "high" : "low");
	return -1;
}

/* ---- touches ------------------------------------------------------------------------------------- */

static struct {
	bool down;
	uint32_t x, y;
} contact[SYNA_MAX_OBJECTS];

static bool
syna_any_down(void)
{
	for (uint32_t i = 0; i < SYNA_MAX_OBJECTS; i++) {
		if (contact[i].down) {
			return true;
		}
	}
	return false;
}

static void
syna_touch_report(const uint8_t *payload, uint32_t length)
{
	static struct syna_object objects[SYNA_MAX_OBJECTS];
	static unsigned shown;
	uint32_t count = app.max_objects ? app.max_objects : SYNA_MAX_OBJECTS;

	if (count > SYNA_MAX_OBJECTS) {
		count = SYNA_MAX_OBJECTS;
	}
	if (syna_parse_touch(touch_config, touch_config_length, payload, length, objects, count) < 0) {
		seen.bad++;
		return;
	}
	seen.reports++;
	for (uint32_t id = 0; id < count; id++) {
		const struct syna_object *o = &objects[id];
		bool finger = o->status == SYNA_OBJECT_FINGER || o->status == SYNA_OBJECT_GLOVED;

		if (!finger) {
			if (contact[id].down) {
				contact[id].down = false;
				annibale_touch_post(ANNIBALE_TOUCH_UP, id, contact[id].x, contact[id].y);
			}
			continue;
		}
		if (shown < 40) {
			shown++;
			printf(TOUCH_BUS_NAME ": finger %u at %u, %u (of %u x %u), size %u x %u\n", id, o->x, o->y, max_x, max_y,
			    o->x_width, o->y_width);
		}
		seen.fingers++;
		seen.last_x = o->x;
		seen.last_y = o->y;
		uint32_t x = o->x >= max_x ? 65535 : o->x * 65535 / max_x;
		uint32_t y = o->y >= max_y ? 65535 : o->y * 65535 / max_y;

		if (flip & 1) {
			x = 65535 - x;
		}
		if (flip & 2) {
			y = 65535 - y;
		}
		if (!contact[id].down) {
			annibale_touch_post(ANNIBALE_TOUCH_DOWN, id, x, y);
		} else if (contact[id].x != x || contact[id].y != y) {
			annibale_touch_post(ANNIBALE_TOUCH_MOVE, id, x, y);
		}
		contact[id].down = true;
		contact[id].x = x;
		contact[id].y = y;
	}
	/* a report long enough to need a second read next time is read whole at once */
	if (length + SYNA_HEADER + 1 > first_read && length + SYNA_HEADER + 8 <= SYNA_FRAME_MAX) {
		first_read = (length + SYNA_HEADER + 8 + 3) & ~3u;
	}
}

static bool reinit_needed;

static void
syna_handle_report(uint8_t code, const uint8_t *payload, uint32_t length)
{
	switch (code) {
	case SYNA_REPORT_TOUCH:
		syna_touch_report(payload, length);
		break;
	case SYNA_REPORT_IDENTIFY:
		/* the chip started over on its own (a watchdog, an ESD event): its settings are gone */
		printf(TOUCH_BUS_NAME ": the chip reset itself; setting it up again\n");
		reinit_needed = true;
		break;
	default:
		break;
	}
}

/* ---- the chip ---------------------------------------------------------------------------------- */

static void
syna_reset_pulse(void)
{
	gpio_set(PIN_RESET, false);
	sleep_ms(10);                   /* reset-active-ms */
	gpio_set(PIN_RESET, true);
	sleep_ms(80);                   /* reset-delay-ms */
}

/* The identify packet the chip sends after a reset, or the answer to asking for one. */
static bool
syna_identify(bool verbose)
{
	uint8_t code = 0;
	uint32_t length = 0;
	bool got = false;

	for (int i = 0; i < 30 && !got; i++) {         /* up to 300 ms for the packet that follows a reset */
		if (!gpio_get(PIN_INT) && syna_read_message(&code, &length) && code == SYNA_REPORT_IDENTIFY) {
			got = true;
			break;
		}
		sleep_ms(10);
	}
	if (!got) {
		int status = syna_command_wait(SYNA_CMD_IDENTIFY, NULL, 0, &length, 200);

		got = status == SYNA_STATUS_OK;
	}
	if (!got || !syna_parse_identify(message + SYNA_HEADER, length, &ident)) {
		if (verbose) {
			printf(TOUCH_BUS_NAME ": no identify packet (first bytes %02x %02x %02x %02x)\n", rx_buf[0], rx_buf[1],
			    rx_buf[2], rx_buf[3]);
		}
		return false;
	}
	printf(TOUCH_BUS_NAME ": %s, firmware build %u, mode %#x, protocol %u, writes of up to %u bytes\n", ident.part,
	    ident.build_id, ident.mode, ident.version, ident.max_write);
	return true;
}

static bool
syna_setup(void)
{
	uint32_t length = 0, lbp = 1;
	int status;

	if (ident.mode != SYNA_MODE_APPLICATION) {
		printf(TOUCH_BUS_NAME ": the chip is in mode %#x, not its application firmware; no touches\n", ident.mode);
		return false;
	}
	status = syna_command_wait(SYNA_CMD_GET_APP_INFO, NULL, 0, &length, SYNA_ANSWER_MS);
	if (status != SYNA_STATUS_OK || !syna_parse_app_info(message + SYNA_HEADER, length, &app)) {
		printf(TOUCH_BUS_NAME ": application info: status %d, %u bytes\n", status, length);
		return false;
	}
	printf(TOUCH_BUS_NAME ": application %u status %u: %u x %u, %u objects, %u x %u image, touch report up to %u bytes\n",
	    app.version, app.status, app.max_x, app.max_y, app.max_objects, app.cols, app.rows, app.max_touch_report);
	if (app.status != 0) {
		printf(TOUCH_BUS_NAME ": the application reports a bad state; no touches\n");
		return false;
	}
	if (app.max_x > 0 && app.max_y > 0) {
		max_x = app.max_x;
		max_y = app.max_y;
	}
	/*
	 * Read the longest answer and report the chip says it sends in one transfer, as the vendor driver
	 * sizes its reads (syna_tcm_v1_set_max_rw_size): the touch report layout did not fit in 64 bytes and
	 * its continued read never came back on the OnePlus 12 (runs 11-13, 2026-12-17).
	 */
	{
		uint32_t longest = app.max_touch_config > app.max_touch_report ? app.max_touch_config : app.max_touch_report;
		uint32_t want = (longest + SYNA_HEADER + 8 + 3) & ~3u;

		if (want > first_read && want <= SYNA_FRAME_MAX) {
			first_read = want;
		}
		printf(TOUCH_BUS_NAME ": layout up to %u bytes, reports up to %u: reading %u bytes at once\n",
		    app.max_touch_config, app.max_touch_report, first_read);
	}
	PE_parse_boot_argn("touch_lbp", &lbp, sizeof(lbp));
	if (lbp) {
		uint8_t dc[3] = { SYNA_DC_LBP_HBP, SYNA_DC_LBP & 0xff, SYNA_DC_LBP >> 8 };

		status = syna_command_wait(SYNA_CMD_SET_DYNAMIC_CONFIG, dc, sizeof(dc), &length, SYNA_ANSWER_MS);
		printf(TOUCH_BUS_NAME ": positions computed by the chip (dynamic config %#x = %u): status %d\n",
		    SYNA_DC_LBP_HBP, SYNA_DC_LBP, status);
	}
	status = syna_command_wait(SYNA_CMD_GET_TOUCH_CONFIG, NULL, 0, &length, SYNA_ANSWER_MS);
	if (status != SYNA_STATUS_OK || length == 0 || length > sizeof(touch_config)) {
		printf(TOUCH_BUS_NAME ": touch report layout: status %d, %u bytes\n", status, length);
		return false;
	}
	memcpy(touch_config, message + SYNA_HEADER, length);
	touch_config_length = length;
	printf(TOUCH_BUS_NAME ": touch report layout, %u bytes:", length);
	for (uint32_t i = 0; i < length && i < 48; i++) {
		printf(" %02x", touch_config[i]);
	}
	printf("\n");
	{
		uint8_t report = SYNA_REPORT_TOUCH;

		status = syna_command_wait(SYNA_CMD_ENABLE_REPORT, &report, 1, &length, SYNA_ANSWER_MS);
		printf(TOUCH_BUS_NAME ": touch reports enabled: status %d\n", status);
	}
	return true;
}

/* ---- power, clocks, bus ---------------------------------------------------------------------------- */

static void
show_state(const char *when)
{
	printf(TOUCH_BUS_NAME ": %s: votes %#x, clocks %#x %#x %#x, rate cfg %#x; pins cs/clk/mosi/miso cfg %#x %#x %#x %#x,"
	    " reset %#x/%u, int %#x/%u, avdd %#x/%u\n", when, rd(GCC_VOTE), rd(GCC_QUP1_M_AHB_CBCR),
	    rd(GCC_QUP1_S_AHB_CBCR), rd(TB_SE_HALT), rd(TB_RCG_CFG), rd(GPIO_CFG(PIN_CS)),
	    rd(GPIO_CFG(PIN_CLK)), rd(GPIO_CFG(PIN_MOSI)), rd(GPIO_CFG(PIN_MISO)), rd(GPIO_CFG(PIN_RESET)),
	    rd(GPIO_IO(PIN_RESET)), rd(GPIO_CFG(PIN_INT)), rd(GPIO_IO(PIN_INT)), rd(GPIO_CFG(PIN_AVDD)), rd(GPIO_IO(PIN_AVDD)));
}

/* The device tree's order: reset held, I/O supply, analog supply, power-delay, then the reset pulse. */
static bool
power_on(void)
{
	gpio_output(PIN_RESET, false, PULL_NONE, 8);
	gpio_configure(PIN_INT, 0, PULL_NONE, 8, false);        /* ts_int_active: input, bias-disable, 8 mA */
	if (!io_supply_on()) {
		printf(TOUCH_BUS_NAME ": the I/O supply did not come on\n");
		return false;
	}
	sleep_ms(5);
	gpio_output(PIN_AVDD, true, PULL_NONE, 2);
	sleep_ms(200);                  /* power-delay-ms */
	return true;
}

static void
use_engine_pins(void)
{
	gpio_configure(PIN_MISO, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
	gpio_configure(PIN_MOSI, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
	gpio_configure(PIN_CLK, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
	gpio_configure(PIN_CS, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
}

static bool
chip_probe(bool verbose)
{
	syna_reset_pulse();
	return syna_identify(verbose);
}

static bool
bring_up(void)
{
	const char *problem = "its clocks cannot be turned on";

	show_state("as found");
	if (touch_steps < 3) {
		return false;
	}
	printf(TOUCH_BUS_NAME ": enabling the panel's touch supplies\n");
	if (!power_on() || touch_steps < 4) {
		return false;
	}
	printf(TOUCH_BUS_NAME ": enabling SPI clocks\n");
	if (clocks_on()) {
		uint32_t spi_hz = 16000000; /* ColorOS DTS synaptics_tcm_hbp@0 runs up to 19.0 MHz */

		printf(TOUCH_BUS_NAME ": serial engine: firmware %#x, interface %#x, parameters %#x, source clock %u Hz\n",
		    rd(GENI_FW_REVISION_RO), rd(GENI_IF_DISABLE_RO), rd(SE_HW_PARAM_0), se_source_hz);
		if (touch_steps < 5) {
			return false;
		}
		PE_parse_boot_argn("touch_spi_hz", &spi_hz, sizeof(spi_hz));
		if (spi_hz < 100000 || spi_hz > 19200000) {
			spi_hz = 16000000;
		}
		printf(TOUCH_BUS_NAME ": the bus at %u Hz or less\n", spi_hz);
		problem = geni_spi_init(spi_hz);
		if (problem == NULL && (rd(GENI_IF_DISABLE_RO) & 1u) != 0u) {
			problem = "serial engine FIFO interface disabled (GSI-only)";
		}
	}
	if (problem == NULL) {
		use_engine_pins();
		spi_transfer = geni_transfer;
		show_state("powered, on the serial engine");
		if (chip_probe(true)) {
			return true;
		}
		printf(TOUCH_BUS_NAME ": no answer through the serial engine; trying the pins by hand\n");
	} else {
		printf(TOUCH_BUS_NAME ": %s; driving the pins by hand\n", problem);
	}
	spi_transfer = bitbang_transfer;
	for (int attempt = 0; attempt < 2; attempt++) {
		bitbang_in = attempt == 0 ? PIN_MISO : PIN_MOSI;
		bitbang_out = attempt == 0 ? PIN_MOSI : PIN_MISO;
		bitbang_init();
		if (chip_probe(true)) {
			printf(TOUCH_BUS_NAME ": the chip answers on pins driven by hand (data in on gpio%u)\n", bitbang_in);
			return true;
		}
	}
	show_state("no answer");
	return false;
}

/* ---- the thread -------------------------------------------------------------------------------- */

/* TLMM interrupt configuration, same layout on SM8650 as on SM8750 (pinctrl-sm8650.c): a falling edge is
 * latched in the status bit with raw status on, while the interrupt itself stays disabled */
#define GPIO_INTR_CFG(n)        (tlmm + 0x1000UL * (n) + 8)
#define GPIO_INTR_STATUS(n)     (tlmm + 0x1000UL * (n) + 0xc)

static void
int_latch_on(void)
{
	uint32_t before = rd(GPIO_INTR_CFG(PIN_INT));

	wr(GPIO_INTR_CFG(PIN_INT), (before & ~0x1fu) | 1u << 4 | 2u << 2 | 1u << 1);
	wr(GPIO_INTR_STATUS(PIN_INT), 0);
}

/* Consume the sticky falling edge only when another read will actually be
 * attempted. After CS rises, an active-low level can briefly describe the
 * report we just read. Re-sample it before starting another 268-byte GPIO
 * transfer, but do not lose a short new pulse whose level is high again. */
static bool
syna_report_waiting(bool just_read)
{
	uint32_t edge = rd(GPIO_INTR_STATUS(PIN_INT)) & 1u;
	bool low = !gpio_get(PIN_INT);
	if (!edge && low && just_read) {
		sleep_us(8);
		edge = rd(GPIO_INTR_STATUS(PIN_INT)) & 1u;
		low = !gpio_get(PIN_INT);
	}
	if (edge) wr(GPIO_INTR_STATUS(PIN_INT), 0);
	return edge || low;
}

static uint64_t
micros_now(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

#define SYNA_ACTIVE_US          1000u
#define SYNA_IDLE_US            2000u
#define SYNA_HOLD_US            500000u
#define SYNA_SLEEP_POLL_MS      500u
#define SYNA_SLEEP_CMD_MS       500u

static void
syna_release_contacts(void)
{
	for (uint32_t id = 0; id < SYNA_MAX_OBJECTS; id++) {
		if (contact[id].down) {
			contact[id].down = false;
			annibale_touch_post(ANNIBALE_TOUCH_UP, id, contact[id].x, contact[id].y);
		}
	}
}

static void
syna_display_power_wake(bool on)
{
	if (on) {
		thread_wakeup(annibale_display_power_event());
	}
}

/* Orderly return / quiesce hook: wakes the sleeping touch thread immediately so loader_return never stalls. */
void annibale_syna_tcm_stop(void);

void
annibale_syna_tcm_stop(void)
{
	__atomic_store_n(&syna_quiescing, true, __ATOMIC_RELEASE);
	thread_wakeup(annibale_display_power_event());
}

static bool
syna_enter_deep_sleep(void)
{
	uint32_t length = 0;
	uint8_t report = SYNA_REPORT_TOUCH;
	int st_dis, st_slp;

	syna_sleep_tried = true;
	syna_release_contacts();
	st_dis = syna_command_wait(SYNA_CMD_DISABLE_REPORT, &report, 1, &length, SYNA_SLEEP_CMD_MS);
	st_slp = syna_command_wait(SYNA_CMD_ENTER_DEEP_SLEEP, NULL, 0, &length, SYNA_SLEEP_CMD_MS);
	if (st_slp != SYNA_STATUS_OK) {
		if (st_slp == SYNA_STATUS_NOT_IMPLEMENTED || st_slp == SYNA_STATUS_CMD_FAILED) {
			syna_sleep_unsupported = true;
		}
		if (syna_sleep_fail_logs < 4) {
			syna_sleep_fail_logs++;
			printf(TOUCH_BUS_NAME ": enter deep sleep failed (dis=%d slp=%d); %s\n", st_dis, st_slp,
			    syna_sleep_unsupported ? "disabling touch_sleep for this boot" : "staying awake until next wake");
		}
		if (st_dis == SYNA_STATUS_OK) {
			(void)syna_command_wait(SYNA_CMD_ENABLE_REPORT, &report, 1, &length, SYNA_SLEEP_CMD_MS);
		}
		return false;
	}
	syna_deep_sleeping = true;
	syna_sleep_count++;
	if (syna_sleep_count <= 16) {
		printf(TOUCH_BUS_NAME ": entered deep sleep (#%u)\n", syna_sleep_count);
	}
	return true;
}

static bool
syna_exit_deep_sleep(void)
{
	uint32_t length = 0;
	uint8_t report = SYNA_REPORT_TOUCH;
	int st_exit, st_en = -1;

	syna_deep_sleeping = false;
	st_exit = syna_command_wait(SYNA_CMD_EXIT_DEEP_SLEEP, NULL, 0, &length, SYNA_SLEEP_CMD_MS);
	if (st_exit == SYNA_STATUS_OK) {
		st_en = syna_command_wait(SYNA_CMD_ENABLE_REPORT, &report, 1, &length, SYNA_SLEEP_CMD_MS);
		if (st_en == SYNA_STATUS_OK) {
			int_latch_on();
			if (syna_sleep_count <= 16) {
				printf(TOUCH_BUS_NAME ": exited deep sleep (#%u)\n", syna_sleep_count);
			}
			return true;
		}
	}
	printf(TOUCH_BUS_NAME ": exit deep sleep failed (exit=%d en=%d); resetting chip\n", st_exit, st_en);
	syna_reset_pulse();
	if (!syna_identify(true) || !syna_setup()) {
		printf(TOUCH_BUS_NAME ": reset fallback after deep sleep failed\n");
		return false;
	}
	int_latch_on();
	return true;
}

static void
syna_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t idle_us = SYNA_IDLE_US, poll_us = 0;
	uint64_t last_active = 0, last_status;

	memset(tx_ff, 0xff, sizeof(tx_ff));
	if (PE_parse_boot_argn("touch_poll_us", &poll_us, sizeof(poll_us)) && poll_us >= 250 && poll_us <= 100000) {
		idle_us = poll_us;
	}
	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	gcc = ml_io_map(GCC_PHYS, GCC_SIZE);
	se = ml_io_map(SE_PHYS, SE_SIZE);
	rsc = ml_io_map(RSC_PHYS, RSC_SIZE);
	rsc_version = (rd(rsc) >> 16) & 0xff;
	cmd_db = ml_io_map_wcomb(CMD_DB_PHYS, CMD_DB_SIZE);
	printf(TOUCH_BUS_NAME ": RPMh controller version %u; command database resource %s = %#x\n", rsc_version,
	    supply_name, rpmh_address(supply_name));
	if (touch_steps == 1 || !bring_up() || !syna_setup()) {
		printf(TOUCH_BUS_NAME ": no touch screen\n");
		thread_terminate(current_thread());
		return;
	}
	int_latch_on();
	if (touch_sleep == 1) {
		annibale_display_power_register_wake(syna_display_power_wake);
	}
	printf(TOUCH_BUS_NAME ": touch screen ready; looking every %u us, %u us while touched, touch_sleep=%u\n",
	    idle_us, SYNA_ACTIVE_US, touch_sleep);
	last_status = micros_now();
	for (;;) {
		if (__atomic_load_n(&syna_quiescing, __ATOMIC_ACQUIRE)) {
			if (syna_deep_sleeping) {
				(void)syna_exit_deep_sleep();
			}
			thread_terminate(current_thread());
			return;
		}
		if (touch_sleep == 1 && annibale_display_is_off()) {
			if (!syna_deep_sleeping && !syna_sleep_tried && !syna_sleep_unsupported) {
				(void)syna_enter_deep_sleep();
			}
			if (syna_deep_sleeping) {
				while (annibale_display_is_off() && !__atomic_load_n(&syna_quiescing, __ATOMIC_ACQUIRE)) {
					event_t ev = annibale_display_power_event();
					assert_wait_timeout(ev, THREAD_UNINT, SYNA_SLEEP_POLL_MS, NSEC_PER_MSEC);
					if (!annibale_display_is_off() || __atomic_load_n(&syna_quiescing, __ATOMIC_ACQUIRE)) {
						thread_wakeup(ev);
					}
					thread_block(THREAD_CONTINUE_NULL);
				}
				if (!syna_exit_deep_sleep()) {
					printf(TOUCH_BUS_NAME ": the touch screen is gone after deep sleep\n");
					thread_terminate(current_thread());
					return;
				}
				if (!annibale_display_is_off()) {
					syna_sleep_tried = false;
				}
				last_active = micros_now();
				continue;
			}
		} else {
			syna_sleep_tried = false;
			if (syna_deep_sleeping) {
				if (!syna_exit_deep_sleep()) {
					printf(TOUCH_BUS_NAME ": the touch screen is gone after deep sleep\n");
					thread_terminate(current_thread());
					return;
				}
			}
		}
		uint64_t now = micros_now();
		/* Check the drain budget first; a seventeenth edge belongs to the next poll. */
		for (int i = 0; i < 16 && syna_report_waiting(i != 0); i++) {
			uint8_t code;
			uint32_t length;

			if (!syna_poll_read(&code, &length)) {
				break;
			}
			if (code >= SYNA_REPORT_IDENTIFY) {
				syna_handle_report(code, message + SYNA_HEADER, length);
			}
			if (code >= SYNA_REPORT_IDENTIFY) last_active = now;
		}
		if (reinit_needed) {
			reinit_needed = false;
			if (!syna_setup()) {
				printf(TOUCH_BUS_NAME ": setting the chip up again failed; trying a reset\n");
				if (!chip_probe(true) || !syna_setup()) {
					printf(TOUCH_BUS_NAME ": the touch screen is gone\n");
					thread_terminate(current_thread());
					return;
				}
			}
		}
		if (now - last_status >= 60000000ULL) {
			last_status = now;
			printf(TOUCH_BUS_NAME ": %u messages (%u idle, %u bad), %u touch reports, %u finger positions, the last at"
			    " %u, %u; interrupt line %s\n", seen.messages, seen.idle, seen.bad, seen.reports, seen.fingers,
			    seen.last_x, seen.last_y, gpio_get(PIN_INT) ? "high" : "low");
		}
		uint32_t dark_us = (annibale_display_is_off() && idle_us < 30000u) ? 30000u : idle_us;
		sleep_us(syna_any_down() || now - last_active < SYNA_HOLD_US ? SYNA_ACTIVE_US : dark_us);
	}
}

void
annibale_syna_tcm_init(void)
{
	uint32_t enabled = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("touchscreen", &enabled, sizeof(enabled)) || !enabled) {
		printf(TOUCH_BUS_NAME ": not started (boot-arg touchscreen=1 starts it)\n");
		return;
	}
	PE_parse_boot_argn("touch_hv_steps", &touch_steps, sizeof(touch_steps));
	if (touch_steps < 1 || touch_steps > 5) {
		touch_steps = 1;
	}
	PE_parse_boot_argn("touch_flip", &flip, sizeof(flip));
	PE_parse_boot_argn("touch_sleep", &touch_sleep, sizeof(touch_sleep));
	PE_parse_boot_argn("touch_short_spi", &touch_short_spi, sizeof(touch_short_spi));
	if (kernel_thread_start(syna_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
