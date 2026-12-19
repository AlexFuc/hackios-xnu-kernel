/*
 * OnePlus 12 (waffle, SM8650 / pineapple) rear camera helpers:
 *   - Rear triple-camera hardware descriptors (LYT-808 main, IMX581 ultra-wide, OV64B40 telephoto)
 *   - Rear VCM/AF actuator control (ANNIBALE_CAMERA_FOCUS) with safe bounds and clean power-down
 *   - Multi-camera sensor table validation hooks (LYT-808 CSIPHY1, IMX581 CSIPHY2, OV64B40 CSIPHY0)
 *
 * Included by annibale_camera_waffle.inc.
 */

#ifndef ANNIBALE_CAMERA_WAFFLE_REAR_INC
#define ANNIBALE_CAMERA_WAFFLE_REAR_INC

/* Rear VCM/AF actuator defaults (DW9768/GT9764V-compatible 10-bit DAC on rear main CCI0 M1) */
#define WCAM_REAR_VCM_SLAVE7            0x0cu
#define WCAM_REAR_VCM_REG_CTRL          0x02u   /* bit 0: 1=standby, 0=active */
#define WCAM_REAR_VCM_REG_DAC_HI        0x03u   /* [1:0] DAC[9:8] */
#define WCAM_REAR_VCM_REG_DAC_LO        0x04u   /* [7:0] DAC[7:0] */
#define WCAM_REAR_VCM_REG_SAC           0x06u   /* SAC mode */
#define WCAM_REAR_VCM_DAC_MAX           1023u
#define WCAM_REAR_VCM_DAC_PARK          512u    /* neutral mid-scale */
#define WCAM_REAR_VCM_STEP_MAX          64u     /* soft-landing max step per write */

/* Rear sensor slot indices in wcam_rear_sensors[] */
#define WCAM_REAR_SLOT_MAIN_LYT808      0u      /* CSIPHY1, CCI0 M1 */
#define WCAM_REAR_SLOT_UW_IMX581        1u      /* CSIPHY2, CCI0 M0 */
#define WCAM_REAR_SLOT_TELE_OV64B40     2u      /* CSIPHY0, CCI1 M0 */

static bool wcam_rear_vcm_powered;
static bool wcam_rear_vcm_active;
static uint32_t wcam_rear_vcm_pos = WCAM_REAR_VCM_DAC_PARK;
static uint32_t wcam_rear_vcm_target = WCAM_REAR_VCM_DAC_PARK;

static bool
wcam_rear_vcm_write8(const struct wcam_rear_sensor *s, uint8_t reg, uint8_t val)
{
	return wcam_rear_reg_write(s, wcam_rear_cci, WCAM_REAR_VCM_SLAVE7, reg, val, 1u);
}

static bool
wcam_rear_vcm_write_dac(const struct wcam_rear_sensor *s, uint32_t dac)
{
	if (dac > WCAM_REAR_VCM_DAC_MAX) {
		dac = WCAM_REAR_VCM_DAC_MAX;
	}
	return wcam_rear_vcm_write8(s, WCAM_REAR_VCM_REG_DAC_HI, (uint8_t)((dac >> 8) & 0x03u)) &&
	       wcam_rear_vcm_write8(s, WCAM_REAR_VCM_REG_DAC_LO, (uint8_t)(dac & 0xffu));
}

static bool
wcam_rear_vcm_walk(const struct wcam_rear_sensor *s, uint32_t target)
{
	if (target > WCAM_REAR_VCM_DAC_MAX) {
		target = WCAM_REAR_VCM_DAC_MAX;
	}
	uint32_t cur = wcam_rear_vcm_pos;
	while (cur != target) {
		if (cur < target) {
			uint32_t diff = target - cur;
			cur += diff > WCAM_REAR_VCM_STEP_MAX ? WCAM_REAR_VCM_STEP_MAX : diff;
		} else {
			uint32_t diff = cur - target;
			cur -= diff > WCAM_REAR_VCM_STEP_MAX ? WCAM_REAR_VCM_STEP_MAX : diff;
		}
		if (!wcam_rear_vcm_write_dac(s, cur)) {
			return false;
		}
		wcam_rear_vcm_pos = cur;
		if (cur != target) {
			delay_for_interval(1500, NSEC_PER_USEC);
		}
	}
	return true;
}

static bool
wcam_rear_vcm_power_up(const struct wcam_rear_sensor *s)
{
	if (wcam_rear_vcm_powered) {
		return true;
	}
	/* OnePlus 12 rear-main AF supply: ldom5 (2.8 V) */
	if (!annibale_rpmh_regulator("ldom5", 2800u, true, ANNIBALE_RPMH_MODE_HPM)) {
		say("rear VCM: ldom5 2.8V vote failed\n");
		return false;
	}
	wcam_rear_vcm_powered = true;
	ms(2);
	/* Bring VCM out of standby into SAC mode at neutral park position */
	if (!wcam_rear_vcm_write8(s, WCAM_REAR_VCM_REG_CTRL, 0x00u) ||
	    !wcam_rear_vcm_write8(s, WCAM_REAR_VCM_REG_SAC, 0x40u) ||
	    !wcam_rear_vcm_write_dac(s, WCAM_REAR_VCM_DAC_PARK)) {
		say("rear VCM: init probe on slave %#x failed (non-fatal)\n", WCAM_REAR_VCM_SLAVE7);
		wcam_rear_vcm_active = false;
		return false;
	}
	wcam_rear_vcm_pos = WCAM_REAR_VCM_DAC_PARK;
	wcam_rear_vcm_active = true;
	return true;
}

static bool
wcam_rear_vcm_set_focus(uint32_t pos)
{
	if (pos > WCAM_REAR_VCM_DAC_MAX) {
		pos = WCAM_REAR_VCM_DAC_MAX;
	}
	wcam_rear_vcm_target = pos;
	if (!wcam_rear_pins) {
		/* Defer hardware write until rear sensor bus is powered */
		return true;
	}
	if (wcam_rear_vcm_active && wcam_rear_vcm_pos == pos) {
		return true;
	}
	const struct wcam_rear_sensor *s = &wcam_rear_sensors[WCAM_REAR_SLOT_MAIN_LYT808];
	if (!wcam_rear_vcm_active && !wcam_rear_vcm_power_up(s)) {
		return false;
	}
	return wcam_rear_vcm_walk(s, pos);
}

static void
wcam_rear_vcm_power_down(void)
{
	if (wcam_rear_vcm_active && wcam_rear_pins) {
		const struct wcam_rear_sensor *s = &wcam_rear_sensors[WCAM_REAR_SLOT_MAIN_LYT808];
		(void)wcam_rear_vcm_walk(s, WCAM_REAR_VCM_DAC_PARK);
		(void)wcam_rear_vcm_write8(s, WCAM_REAR_VCM_REG_CTRL, 0x01u); /* standby */
		ms(2);
	}
	wcam_rear_vcm_active = false;
	wcam_rear_vcm_pos = WCAM_REAR_VCM_DAC_PARK;
	if (wcam_rear_vcm_powered) {
		(void)annibale_rpmh_regulator("ldom5", 2800u, false, ANNIBALE_RPMH_MODE_NONE);
		wcam_rear_vcm_powered = false;
	}
}

/* Multi-camera sensor table validation hooks (LYT-808, IMX581, OV64B40) */
static int
wcam_rear_slot_for_tab(const struct wcam_tab *t)
{
	if (t == NULL || !t->init_count || !t->mode_count || !t->on_count || !t->off_count) {
		return -1;
	}
	if (t->slave == 0x1au && t->id_reg == 0x0016u && t->id == 0x9186u && t->lanes == 3u) {
		return (int)WCAM_REAR_SLOT_MAIN_LYT808;
	}
	if (t->slave == 0x1au && t->id_reg == 0x0016u && t->id == 0x0581u && (t->lanes == 3u || t->lanes == 4u)) {
		return (int)WCAM_REAR_SLOT_UW_IMX581;
	}
	if (t->slave == 0x10u && t->id_reg == 0x300bu && t->id == 0x6442u && (t->lanes == 3u || t->lanes == 4u)) {
		return (int)WCAM_REAR_SLOT_TELE_OV64B40;
	}
	return -1;
}

#endif /* ANNIBALE_CAMERA_WAFFLE_REAR_INC */
