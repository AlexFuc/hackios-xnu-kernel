/*
 * OnePlus 12 (waffle, SM8650): the front camera, first steps; boot-arg waffle_cam=N.
 *
 * The phone's cameras (its device tree and the sensor modules under /odm/lib64/camera):
 *   rear main    Sony LYT-808  (sunny)  CCI0 master 1, CSIPHY1, MCLK1, reset CAM_RESET1
 *   ultra-wide   Sony IMX581   (qtech)  CCI0 master 0, CSIPHY2, MCLK2
 *   telephoto    OmniVision OV64B40 (sunny) CCI1 master 0, CSIPHY0, MCLK3
 *   front        Sony IMX615   (qtech)  QUPv3_2 SE9 I2C (i2c@884000), CSIPHY4, MCLK4
 * The front one is on the same bus and pins as the K90's front camera (GPIO4 SDA, GPIO5 SCL, reset GPIO7),
 * so it goes first, with the bus driven by software as the K90's camera driver and this phone's alert
 * slider do it.
 *
 * Its node (qupv3_2 i2c@884000 / qcom,cam-sensor3): reg 0x20, cam_vana 2.8 V on pm8010n_l4 (RPMh ldon4),
 * cam_vdig 1.1 V on pm8010n_l2 (ldon2), cam_vio 1.8 V on pm8010n_l3 (ldon3), cam_clk the camera clock
 * controller's titan_top GDSC; MCLK4 at 19.2 MHz on GPIO104 (function 1, cam_aon_mclk4), CAM_RESET4 GPIO7.
 * The camera clock controller (clock-controller@ade0000, mainline camcc-sm8650.c): titan_top GDSCR 0x132bc,
 * MCLK4 RCG 0x15070 (XO is source 0), its branch 0x15088; it runs on MMCX and MXC (vdd_mm, vdd_mxc).
 * GCC keeps its AHB and XO clocks on (0x26004, 0x26028; gcc-sm8650.c).
 *
 *   1  reads only: the pins, the GDSC, the MCLK4 clock and the GCC camera clocks
 *   2  power on in the module's order (vio, vana, vdig), the GDSC, MCLK4 at 19.2 MHz, the reset released,
 *      then the sensor's model id (Sony: 16-bit register 0x0016, IMX615 = 0x0615) at each likely address;
 *      everything put back off afterwards
 *   3  as 2, but left powered (the next steps' start)
 *
 * The reset pin, like SDA and SCL, is an eGPIO: it must be claimed (CFG bit 12) or it does not move;
 * waffle_cam_egpio=0 skips that for the reset pin, to compare with the runs before it was found.
 */

#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/annibale_rpmh.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);

void annibale_waffle_camera_init(void);

#define say(...)                printf("wcam: " __VA_ARGS__)

#define TLMM_PHYS               0x0f100000UL
#define TLMM_SIZE               0x00150000UL
#define CAMCC_PHYS              0x0ade0000UL
#define CAMCC_SIZE              0x00020000UL
#define GCC_PHYS                0x00100000UL
#define GCC_SIZE                0x001f4200UL

#define PIN_SDA                 4u
#define PIN_SCL                 5u
#define PIN_RESET               7u
#define PIN_MCLK                104u
#define MCLK_FUNCTION           1u

#define GPIO_CFG(p)             (tlmm + 0x1000UL * (p))
#define GPIO_IO(p)              (tlmm + 0x1000UL * (p) + 4UL)

#define CAMCC_TITAN_TOP_GDSCR   0x132bcu
#define CAMCC_MCLK4_CMD_RCGR    0x15070u
#define CAMCC_MCLK4_CBCR        0x15088u
#define GCC_CAMERA_AHB_CBCR     0x26004u
#define GCC_CAMERA_XO_CBCR      0x26028u

#define SONY_MODEL_ID           0x0016u

static vm_offset_t tlmm, camcc, gcc;
static uint32_t cam_level;

static inline uint32_t
rd(vm_offset_t reg)
{
	return *(volatile uint32_t *)reg;
}

static inline void
wr(vm_offset_t reg, uint32_t val)
{
	*(volatile uint32_t *)reg = val;
	__builtin_arm_dsb(0xf);
}

static void
ms(uint32_t n)
{
	delay_for_interval(n, NSEC_PER_MSEC);
}

/* ---- the bus, by software (as annibale_waffle_trikey.c) --------------------------------------------- */

static uint32_t
od_input_cfg(unsigned pin)
{
	uint32_t cfg = rd(GPIO_CFG(pin));

	cfg = (cfg & ~0x3ffu) | 3u;             /* function 0, pull-up, input */
	if (cfg & (1u << 11)) {
		cfg |= (1u << 12);
	}
	return cfg;
}

static uint32_t
od_low_cfg(unsigned pin)
{
	return (od_input_cfg(pin) & ~0x1c0u) | (1u << 9) | (2u << 6);
}

static bool
gpio_in(unsigned pin)
{
	return (rd(GPIO_IO(pin)) & 1u) != 0;
}

static void
i2c_delay(void)
{
	delay_for_interval(4, NSEC_PER_USEC);
}

static bool
i2c_scl_high(void)
{
	wr(GPIO_CFG(PIN_SCL), od_input_cfg(PIN_SCL));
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
	wr(GPIO_IO(PIN_SCL), 0);
	wr(GPIO_CFG(PIN_SCL), od_low_cfg(PIN_SCL));
	i2c_delay();
}

static void
i2c_sda_set(bool high)
{
	if (high) {
		wr(GPIO_CFG(PIN_SDA), od_input_cfg(PIN_SDA));
	} else {
		wr(GPIO_IO(PIN_SDA), 0);
		wr(GPIO_CFG(PIN_SDA), od_low_cfg(PIN_SDA));
	}
}

static bool
i2c_recover(void)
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

/* a 16-bit register's two bytes at 7-bit address addr */
static bool
sensor_read16(uint8_t addr, uint16_t reg, uint16_t *value)
{
	uint8_t b[2] = { 0, 0 };
	bool ok;

	if (!i2c_start()) {
		return false;
	}
	ok = i2c_write_byte((uint8_t)(addr << 1)) && i2c_write_byte((uint8_t)(reg >> 8)) &&
	    i2c_write_byte((uint8_t)reg) && i2c_start() && i2c_write_byte((uint8_t)((addr << 1) | 1u)) &&
	    i2c_read_byte(true, &b[0]) && i2c_read_byte(false, &b[1]);
	ok = i2c_stop() && ok;
	if (ok) {
		*value = (uint16_t)(b[0] << 8 | b[1]);
	}
	return ok;
}

/* ---- the steps -------------------------------------------------------------------------------------- */

static void
show(const char *when)
{
	say("%s: pins: SDA GPIO%u cfg %#x io %#x, SCL GPIO%u cfg %#x io %#x, reset GPIO%u cfg %#x io %#x, "
	    "MCLK GPIO%u cfg %#x\n", when, PIN_SDA, rd(GPIO_CFG(PIN_SDA)), rd(GPIO_IO(PIN_SDA)), PIN_SCL,
	    rd(GPIO_CFG(PIN_SCL)), rd(GPIO_IO(PIN_SCL)), PIN_RESET, rd(GPIO_CFG(PIN_RESET)), rd(GPIO_IO(PIN_RESET)),
	    PIN_MCLK, rd(GPIO_CFG(PIN_MCLK)));
	say("%s: GCC camera AHB %#x XO %#x; camcc titan_top GDSCR %#x (CFG %#x), MCLK4 RCG %#x CFG %#x, branch %#x\n",
	    when, rd(gcc + GCC_CAMERA_AHB_CBCR), rd(gcc + GCC_CAMERA_XO_CBCR), rd(camcc + CAMCC_TITAN_TOP_GDSCR),
	    rd(camcc + CAMCC_TITAN_TOP_GDSCR + 4), rd(camcc + CAMCC_MCLK4_CMD_RCGR), rd(camcc + CAMCC_MCLK4_CMD_RCGR + 4),
	    rd(camcc + CAMCC_MCLK4_CBCR));
}

static bool
supplies(bool on)
{
	bool ok = true;

	if (on) {
		/* the rails the camera clock controller runs on, then the module's: vio, vana, vdig */
		ok = annibale_rpmh_arc_vote("mmcx.lvl", ANNIBALE_RPMPD_LEVEL_NOM) && ok;
		ok = annibale_rpmh_arc_vote("mxc.lvl", ANNIBALE_RPMPD_LEVEL_NOM) && ok;
		ok = annibale_rpmh_regulator("ldon3", 1800u, true, ANNIBALE_RPMH_MODE_HPM) && ok;
		ms(1);
		ok = annibale_rpmh_regulator("ldon4", 2800u, true, ANNIBALE_RPMH_MODE_HPM) && ok;
		ms(1);
		ok = annibale_rpmh_regulator("ldon2", 1100u, true, ANNIBALE_RPMH_MODE_HPM) && ok;
		ms(2);
	} else {
		ok = annibale_rpmh_regulator("ldon2", 1100u, false, ANNIBALE_RPMH_MODE_NONE) && ok;
		ok = annibale_rpmh_regulator("ldon4", 2800u, false, ANNIBALE_RPMH_MODE_NONE) && ok;
		ok = annibale_rpmh_regulator("ldon3", 1800u, false, ANNIBALE_RPMH_MODE_NONE) && ok;
	}
	say("supplies %s: %s\n", on ? "on (MMCX, MXC nominal; ldon3 1.8 V, ldon4 2.8 V, ldon2 1.1 V)" : "off",
	    ok ? "voted" : "a vote failed");
	return ok;
}

static bool
gdsc_on(void)
{
	uint32_t g = rd(camcc + CAMCC_TITAN_TOP_GDSCR);

	if ((g & (1u << 31)) != 0) {
		say("titan_top GDSC already on (%#x)\n", g);
		return true;
	}
	wr(camcc + CAMCC_TITAN_TOP_GDSCR, g & ~1u);     /* SW_COLLAPSE off */
	for (unsigned us = 0; us < 2000; us += 10) {
		if ((rd(camcc + CAMCC_TITAN_TOP_GDSCR) & (1u << 31)) != 0) {
			say("titan_top GDSC on after %u us (%#x)\n", us, rd(camcc + CAMCC_TITAN_TOP_GDSCR));
			return true;
		}
		delay_for_interval(10, NSEC_PER_USEC);
	}
	say("titan_top GDSC did not come on: %#x CFG %#x\n", rd(camcc + CAMCC_TITAN_TOP_GDSCR),
	    rd(camcc + CAMCC_TITAN_TOP_GDSCR + 4));
	return false;
}

/* MCLK4 at 19.2 MHz: XO (source 0) divided by 1 (half-integer field 2*1-1), no M/N */
static bool
mclk_on(void)
{
	wr(camcc + CAMCC_MCLK4_CMD_RCGR + 4, (0u << 8) | 1u);
	wr(camcc + CAMCC_MCLK4_CMD_RCGR, rd(camcc + CAMCC_MCLK4_CMD_RCGR) | 1u);
	for (unsigned i = 0; i < 500 && (rd(camcc + CAMCC_MCLK4_CMD_RCGR) & 1u) != 0; i++) {
		delay_for_interval(1, NSEC_PER_USEC);
	}
	wr(camcc + CAMCC_MCLK4_CBCR, rd(camcc + CAMCC_MCLK4_CBCR) | 1u);
	for (unsigned i = 0; i < 500; i++) {
		if ((rd(camcc + CAMCC_MCLK4_CBCR) & (1u << 31)) == 0) {
			/* the pin: function 1, 2 mA, no pull */
			wr(GPIO_CFG(PIN_MCLK), MCLK_FUNCTION << 2);
			say("MCLK4 at 19.2 MHz: RCG %#x CFG %#x branch %#x; GPIO%u cfg %#x\n",
			    rd(camcc + CAMCC_MCLK4_CMD_RCGR), rd(camcc + CAMCC_MCLK4_CMD_RCGR + 4),
			    rd(camcc + CAMCC_MCLK4_CBCR), PIN_MCLK, rd(GPIO_CFG(PIN_MCLK)));
			return true;
		}
		delay_for_interval(1, NSEC_PER_USEC);
	}
	say("MCLK4 branch did not run: RCG %#x CFG %#x branch %#x\n", rd(camcc + CAMCC_MCLK4_CMD_RCGR),
	    rd(camcc + CAMCC_MCLK4_CMD_RCGR + 4), rd(camcc + CAMCC_MCLK4_CBCR));
	return false;
}

static void
mclk_off(void)
{
	wr(GPIO_CFG(PIN_MCLK), 1u);     /* GPIO, pull-down, input */
	wr(camcc + CAMCC_MCLK4_CBCR, rd(camcc + CAMCC_MCLK4_CBCR) & ~1u);
}

/*
 * GPIO0..7 are eGPIOs on SM8650 (pinctrl-sm8650.c: their tenth function is egpio): bit 11 of the pin's
 * CFG says so, and bit 12 says who drives the pad. With bit 12 clear the pad is the island's, and what
 * TLMM's IO register says goes nowhere: the reset was written high and read back low, and the sensor
 * stayed in reset. The K90 driver claims the pin (tlmm_config_pin); this one now does too.
 * waffle_cam_egpio=0 leaves bit 12 clear again (the old behaviour, to compare).
 */
static uint32_t cam_claim_egpio = 1;

static void
reset_line(bool high)
{
	uint32_t cfg = (1u << 9);               /* function 0, output, 2 mA, no pull */

	if (cam_claim_egpio && (rd(GPIO_CFG(PIN_RESET)) & (1u << 11)) != 0) {
		cfg |= (1u << 12);
	}
	wr(GPIO_IO(PIN_RESET), high ? 2u : 0u);
	wr(GPIO_CFG(PIN_RESET), cfg);
	delay_for_interval(5, NSEC_PER_USEC);
	say("reset GPIO%u %s: cfg %#x io %#x (pad %s)\n", PIN_RESET, high ? "high" : "low",
	    rd(GPIO_CFG(PIN_RESET)), rd(GPIO_IO(PIN_RESET)), (rd(GPIO_IO(PIN_RESET)) & 1u) ? "high" : "low");
}

static void
probe_id(void)
{
	static const uint8_t addrs[] = { 0x10, 0x1a, 0x20, 0x36, 0x37 };
	bool found = false;

	say("bus %s before the id reads (SDA %u SCL %u)\n", i2c_recover() ? "idle" : "stuck",
	    gpio_in(PIN_SDA) ? 1u : 0u, gpio_in(PIN_SCL) ? 1u : 0u);
	for (unsigned i = 0; i < sizeof(addrs); i++) {
		uint16_t id = 0;

		if (sensor_read16(addrs[i], SONY_MODEL_ID, &id)) {
			say("0x%02x answers: model id (0x0016) %#06x%s\n", addrs[i], id,
			    id == 0x0615 ? " -- the IMX615" : "");
			found = true;
		} else {
			say("0x%02x: no answer\n", addrs[i]);
		}
	}
	if (!found) {
		say("THE FRONT SENSOR DID NOT ANSWER at any address\n");
	}
}

static void
camera_thread(void *arg __unused, wait_result_t wr_ __unused)
{
	show("as found");
	if (cam_level >= 2) {
		bool powered = supplies(true);
		bool clocked = gdsc_on() && mclk_on();

		reset_line(false);
		ms(2);
		reset_line(true);
		ms(12);
		say("powered %s, clocked %s; reset released\n", powered ? "yes" : "no", clocked ? "yes" : "no");
		show("powered");
		probe_id();
		if (cam_level == 2) {
			reset_line(false);
			mclk_off();
			(void)supplies(false);
			show("put back");
		}
	}
	say("done\n");
	thread_terminate(current_thread());
}

void
annibale_waffle_camera_init(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("waffle_cam", &cam_level, sizeof(cam_level)) || cam_level == 0) {
		return;
	}
	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	camcc = ml_io_map(CAMCC_PHYS, CAMCC_SIZE);
	gcc = ml_io_map(GCC_PHYS, GCC_SIZE);
	if (tlmm == 0 || camcc == 0 || gcc == 0) {
		say("cannot map TLMM, the camera clock controller or GCC\n");
		return;
	}
	(void)PE_parse_boot_argn("waffle_cam_egpio", &cam_claim_egpio, sizeof(cam_claim_egpio));
	say("waffle_cam=%u: the front camera (IMX615 on QUPv3_2 SE9, GPIO4/5); reset eGPIO claimed: %s\n",
	    cam_level, cam_claim_egpio ? "yes" : "no (waffle_cam_egpio=0)");
	if (kernel_thread_start(camera_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "waffle-camera");
		thread_deallocate(thread);
	}
}
