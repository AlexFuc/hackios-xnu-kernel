/*
 * OnePlus 12 (waffle, SM8650 / pineapple) rear camera helpers:
 *   - Rear triple-camera hardware descriptors (LYT-808 main, IMX581 ultra-wide, OV64B40 telephoto)
 *   - Rear VCM/AF actuator control: AKM AK7316 closed-loop Hall VCM on CCI0 M1 (slave 0x0c, 8-bit reg addr,
 *     ldom5 = 3000 mV) + DW9828 OIS power rail (ldom7 = 3000 mV)
 *   - Multi-camera sensor table validation hooks (LYT-808 CSIPHY1, IMX581 CSIPHY2, OV64B40 CSIPHY0)
 *
 * Included by annibale_camera_waffle.inc.
 */

#ifndef ANNIBALE_CAMERA_WAFFLE_REAR_INC
#define ANNIBALE_CAMERA_WAFFLE_REAR_INC

/* AKM AK7316 closed-loop Hall-effect VCM on OnePlus 12 rear-main (CCI0 M1, 7-bit slave 0x0c) */
#define WCAM_REAR_VCM_SLAVE7            0x0cu
#define WCAM_REAR_VCM_REG_POS_MSB       0x00u   /* 2-byte BE target: (dac & 0x3ff) << 6 */
#define WCAM_REAR_VCM_REG_POS_LSB       0x01u
#define WCAM_REAR_VCM_REG_MODE          0x02u   /* 0x00 = Active servo, 0x40 = Standby */
#define WCAM_REAR_VCM_MODE_ACTIVE       0x00u
#define WCAM_REAR_VCM_MODE_STANDBY      0x40u
#define WCAM_REAR_VCM_DAC_MAX           1023u
#define WCAM_REAR_VCM_DAC_PARK          240u    /* normal 1-3m hyperfocal focus (240 << 6 = 0x3c00) */
#define WCAM_REAR_VCM_STEP_MAX          256u    /* AK7316 closed-loop Hall servo max step */

/* Dongwoon DW9828C 2-axis OIS driver on OnePlus 12 rear-main (7-bit slave 0x0e, ldom7 = 3000 mV) */
#define WCAM_REAR_OIS_SLAVE7            0x0eu

/* P24C256F rear-main LYT-808 calibration EEPROM on CCI0 M1 (7-bit slave 0x50, 16-bit reg addr) */
#define WCAM_REAR_EEPROM_SLAVE7         0x50u
#define WCAM_REAR_EEPROM_BYTES          0x1e20u /* 7712 B: AF (0x0092/0x0094) + H/V GainMap + H/V DCC */

/* Rear sensor slot indices in wcam_rear_sensors[] */
#define WCAM_REAR_SLOT_MAIN_LYT808      0u      /* CSIPHY1, CCI0 M1 */
#define WCAM_REAR_SLOT_UW_IMX581        1u      /* CSIPHY2, CCI0 M0 */
#define WCAM_REAR_SLOT_TELE_OV64B40     2u      /* CSIPHY0, CCI1 M0 */

/* Fail-soft ADSP FastRPC static PD "oispd" helpers (annibale_adsp_fastrpc_rpc.inc, waffle-only). */
extern bool annibale_adsp_oispd_attach(void);
extern void annibale_adsp_oispd_detach(void);
extern void annibale_adsp_oispd_quiesce(void);

/*
 * Verified LYT-808 same-link (2003.2 Msps C-PHY, pclk=1373.62 MHz, LLP=9696) mode register deltas
 * relative to baseline Mode 21 (4096x3072@30fps, FLL=7528, y_start=0, y_end=6143, y_out=3072):
 *   - Mode 2  (4096x3072@60fps): 2-reg delta (0x0340/0x0341 = 0x0eb4)
 *   - Mode 3  (4096x2304@30fps): 4-reg delta (0x0346=0x03, 0x034a=0x14, 0x034e=0x09, 0x040e=0x09)
 *   - Mode 4/26 (4096x2304@60fps): 6-reg delta (FLL + 16:9 vertical crop)
 */
struct wcam_lyt808_mode_spec {
	uint32_t mode;
	uint32_t width;
	uint32_t height;
	uint32_t fps_milli;
	uint32_t frame_length;
	uint32_t pd_width;
	uint32_t pd_height;
	uint32_t settle;
	uint8_t  r0340, r0341;
	uint8_t  r0346, r034a;
	uint8_t  r034e, r040e;
};

static const struct wcam_lyt808_mode_spec wcam_lyt808_2p0g_modes[] = {
	{ 21u, 4096u, 3072u, 30000u, 7528u, 4096u, 768u, 45u, 0x1du, 0x68u, 0x00u, 0x17u, 0x0cu, 0x0cu },
	{  2u, 4096u, 3072u, 60000u, 3764u, 4096u, 768u, 25u, 0x0eu, 0xb4u, 0x00u, 0x17u, 0x0cu, 0x0cu },
	{  3u, 4096u, 2304u, 30000u, 7528u, 4096u, 576u, 45u, 0x1du, 0x68u, 0x03u, 0x14u, 0x09u, 0x09u },
	{  4u, 4096u, 2304u, 60000u, 3764u, 4096u, 576u, 60u, 0x0eu, 0xb4u, 0x03u, 0x14u, 0x09u, 0x09u },
	{ 26u, 4096u, 2304u, 60000u, 3764u, 4096u, 576u, 60u, 0x0eu, 0xb4u, 0x03u, 0x14u, 0x09u, 0x09u },
};

static const struct wcam_lyt808_mode_spec *
wcam_rear_lyt808_mode_spec(uint32_t hw_mode)
{
	for (size_t i = 0; i < sizeof(wcam_lyt808_2p0g_modes) / sizeof(wcam_lyt808_2p0g_modes[0]); i++) {
		if (wcam_lyt808_2p0g_modes[i].mode == hw_mode) {
			return &wcam_lyt808_2p0g_modes[i];
		}
	}
	return NULL;
}

static bool
wcam_rear_lyt808_write_delta(const struct wcam_rear_sensor *s, uint8_t slave,
    const struct wcam_lyt808_mode_spec *from, const struct wcam_lyt808_mode_spec *to,
    bool group_hold, uint32_t exp_clamp)
{
	if (s == NULL || to == NULL) {
		return false;
	}
	bool wr_fll = (from == NULL) || (from->r0340 != to->r0340) || (from->r0341 != to->r0341);
	bool wr_crop = (from == NULL) || (from->r0346 != to->r0346) || (from->r034a != to->r034a) ||
	    (from->r034e != to->r034e) || (from->r040e != to->r040e);
	if (!wr_fll && !wr_crop) {
		return true;
	}
	if (group_hold && !wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x0104u, 1u, 1u)) {
		return false;
	}
	bool ok = true;
	if (wr_fll) {
		ok = wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x0340u, to->r0340, 1u) &&
		    wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x0341u, to->r0341, 1u);
	}
	if (ok && group_hold && exp_clamp != 0u) {
		ok = wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x0202u, (uint8_t)(exp_clamp >> 8), 1u) &&
		    wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x0203u, (uint8_t)exp_clamp, 1u);
	}
	if (ok && wr_crop) {
		ok = wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x0346u, to->r0346, 1u) &&
		    wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x034au, to->r034a, 1u) &&
		    wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x034eu, to->r034e, 1u) &&
		    wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x040eu, to->r040e, 1u);
	}
	if (group_hold) {
		ok = wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x0104u, 0u, 1u) && ok;
	}
	return ok;
}

static bool wcam_rear_vcm_powered;
static bool wcam_rear_ois_powered;
static bool wcam_rear_ois_attached;
static bool wcam_rear_vcm_active;
static uint32_t wcam_rear_vcm_pos = WCAM_REAR_VCM_DAC_PARK;
static uint32_t wcam_rear_vcm_target = WCAM_REAR_VCM_DAC_PARK;

static uint8_t wcam_rear_eeprom[WCAM_REAR_EEPROM_BYTES];
static bool wcam_rear_eeprom_valid;
static bool wcam_rear_eeprom_logged;

static bool
wcam_rear_vcm_write8(const struct wcam_rear_sensor *s, uint8_t reg, uint8_t val)
{
	return wcam_rear_reg_write8(s, wcam_rear_cci, WCAM_REAR_VCM_SLAVE7, reg, val, 1u);
}

static bool
wcam_rear_vcm_write_dac(const struct wcam_rear_sensor *s, uint32_t dac)
{
	if (dac > WCAM_REAR_VCM_DAC_MAX) {
		dac = WCAM_REAR_VCM_DAC_MAX;
	}
	/* AK7316 position register 0x00/0x01: 10-bit DAC left-shifted by 6 bits, big-endian. */
	uint16_t raw = (uint16_t)((dac & 0x3ffu) << 6);
	return wcam_rear_reg_write8(s, wcam_rear_cci, WCAM_REAR_VCM_SLAVE7,
	    WCAM_REAR_VCM_REG_POS_MSB, raw, 2u);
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
			delay_for_interval(1000, NSEC_PER_USEC);
		}
	}
	return true;
}

static void
wcam_rear_ois_probe(const struct wcam_rear_sensor *s)
{
	uint8_t regs[6] = { 0 };
	uint32_t ack = 0u;

	for (uint8_t r = 0u; r < 6u; r++) {
		if (!wcam_rear_reg_read8(s, wcam_rear_cci, WCAM_REAR_OIS_SLAVE7, r, &regs[r])) {
			if (r == 0u) {
				break;
			}
		} else {
			ack++;
		}
	}
	say("rear OIS: DW9828C probe @0x0e ack=%u regs=%02x %02x %02x %02x %02x %02x\n",
	    ack, regs[0], regs[1], regs[2], regs[3], regs[4], regs[5]);
}

static void
wcam_rear_ois_rails_up(void)
{
	/*
	 * OnePlus 12 rear-main DW9828C SOIS + AK7316 supplies (live-dts.txt):
	 *   ldon3 (1.8 V cam_vio) is owned by wcam_rear_begin()/wcam_rear_end() (s->rails[0]) and is
	 *   already active before VCM/OIS bring-up; vote only ldom5 (3.0 V VAF) + ldom7 (3.0 V OIS)
	 *   here so teardown never drops cam_vio while the sensor's MCLK/RST are still active.
	 */
	if (!wcam_rear_vcm_powered) {
		if (annibale_rpmh_regulator("ldom5", 3000u, true, ANNIBALE_RPMH_MODE_HPM)) {
			wcam_rear_vcm_powered = true;
		}
	}
	if (!wcam_rear_ois_powered) {
		if (annibale_rpmh_regulator("ldom7", 3000u, true, ANNIBALE_RPMH_MODE_HPM)) {
			wcam_rear_ois_powered = true;
		}
	}
}

static void
wcam_rear_ois_rails_down(void)
{
	if (wcam_rear_ois_attached) {
		annibale_adsp_oispd_detach();
		wcam_rear_ois_attached = false;
	}
	if (wcam_rear_ois_powered) {
		(void)annibale_rpmh_regulator("ldom7", 3000u, false, ANNIBALE_RPMH_MODE_NONE);
		wcam_rear_ois_powered = false;
	}
	if (wcam_rear_vcm_powered) {
		(void)annibale_rpmh_regulator("ldom5", 3000u, false, ANNIBALE_RPMH_MODE_NONE);
		wcam_rear_vcm_powered = false;
	}
}

static void
wcam_rear_ois_quiesce(void)
{
	/* Lockless orderly-return cleanup: clear local & ADSP tracking without blocking on locks. */
	annibale_adsp_oispd_quiesce();
	wcam_rear_ois_attached = false;
	wcam_rear_vcm_active = false;
}

static bool
wcam_rear_vcm_power_up(const struct wcam_rear_sensor *s)
{
	static const struct {
		uint8_t  reg;
		uint8_t  val;
		uint32_t delay_us;
	} ak7316_init[] = {
		{ WCAM_REAR_VCM_REG_MODE,    WCAM_REAR_VCM_MODE_STANDBY, 2800u },
		{ WCAM_REAR_VCM_REG_MODE,    WCAM_REAR_VCM_MODE_STANDBY, 2800u },
		{ 0xaeu,                     0x3bu,                       100u }, /* unlock setting regs */
		{ 0x16u,                     0x20u,                       100u },
		{ 0x09u,                     0x00u,                       100u },
		{ 0xaeu,                     0x00u,                        50u }, /* lock setting regs */
		{ WCAM_REAR_VCM_REG_POS_MSB, 0x3cu,                        50u }, /* park 240 MSB (0x3c00) */
		{ WCAM_REAR_VCM_REG_POS_LSB, 0x00u,                        50u }, /* park 240 LSB */
		{ WCAM_REAR_VCM_REG_MODE,    WCAM_REAR_VCM_MODE_ACTIVE,  2800u }, /* closed-loop Active */
	};

	if (wcam_rear_vcm_powered && wcam_rear_vcm_active) {
		return true;
	}
	wcam_rear_ois_rails_up();
	if (!wcam_rear_vcm_powered) {
		say("rear VCM: ldom5 3.0V vote failed\n");
		wcam_rear_ois_rails_down();
		return false;
	}
	ms(5);

	/* Fail-soft ADSP "oispd" static PD attach for DW9828C SOIS (strictly non-blocking/non-fatal). */
	if (wcam_rear_ois_powered && !wcam_rear_ois_attached) {
		wcam_rear_ois_attached = annibale_adsp_oispd_attach();
		if (wcam_rear_ois_attached) {
			say("rear OIS: DW9828C SOIS oispd attach requested (ldon3/ldom5/ldom7 active)\n");
		}
	}

	/* Read-only DW9828C OIS probe on CCI0 M1 (0x0e); strictly decoupled from AK7316 VCM init. */
	if (wcam_rear_ois_powered) {
		wcam_rear_ois_probe(s);
	}

	for (size_t i = 0; i < sizeof(ak7316_init) / sizeof(ak7316_init[0]); i++) {
		if (!wcam_rear_vcm_write8(s, ak7316_init[i].reg, ak7316_init[i].val)) {
			say("rear VCM: AK7316 init step %zu (reg %#x=%#x) failed (non-fatal)\n",
			    i, ak7316_init[i].reg, ak7316_init[i].val);
			wcam_rear_vcm_active = false;
			return false;
		}
		if (ak7316_init[i].delay_us != 0u) {
			delay_for_interval(ak7316_init[i].delay_us, NSEC_PER_USEC);
		}
	}
	wcam_rear_vcm_pos = WCAM_REAR_VCM_DAC_PARK;
	wcam_rear_vcm_target = WCAM_REAR_VCM_DAC_PARK;
	wcam_rear_vcm_active = true;
	say("rear VCM: AK7316 active (ldom5=3.0V ois_ldom7=%u oispd=%u pos=%u)\n",
	    wcam_rear_ois_powered ? 1u : 0u, wcam_rear_ois_attached ? 1u : 0u, wcam_rear_vcm_pos);
	return true;
}

static bool
wcam_rear_vcm_apply_pending(void)
{
	if (!wcam_rear_pins || !wcam_rear_vcm_active) {
		return false;
	}
	uint32_t target = wcam_rear_vcm_target;
	if (target > WCAM_REAR_VCM_DAC_MAX) {
		target = WCAM_REAR_VCM_DAC_MAX;
	}
	if (wcam_rear_vcm_pos == target) {
		return true;
	}
	const struct wcam_rear_sensor *s = &wcam_rear_sensors[WCAM_REAR_SLOT_MAIN_LYT808];
	return wcam_rear_vcm_walk(s, target);
}

static void
wcam_rear_vcm_power_down(void)
{
	if (wcam_rear_vcm_active && wcam_rear_pins) {
		const struct wcam_rear_sensor *s = &wcam_rear_sensors[WCAM_REAR_SLOT_MAIN_LYT808];
		(void)wcam_rear_vcm_walk(s, WCAM_REAR_VCM_DAC_PARK);
		(void)wcam_rear_vcm_write8(s, WCAM_REAR_VCM_REG_MODE, WCAM_REAR_VCM_MODE_STANDBY);
		delay_for_interval(600, NSEC_PER_USEC);
	}
	wcam_rear_vcm_active = false;
	wcam_rear_vcm_pos = WCAM_REAR_VCM_DAC_PARK;
	wcam_rear_vcm_target = WCAM_REAR_VCM_DAC_PARK;
	wcam_rear_ois_rails_down();
}

static inline uint16_t
wcam_rear_eeprom_u16_le(uint32_t off)
{
	return (uint16_t)((uint16_t)wcam_rear_eeprom[off] |
	    ((uint16_t)wcam_rear_eeprom[off + 1u] << 8));
}

/*
 * Read 0x1e20 bytes (7712 B) once from OnePlus 12 LYT-808 P24C256F EEPROM (CCI0 M1, slave 0x50,
 * 16-bit address). Non-fatal if absent or unreadable; recovers CCI0 M1 cleanly on NACK/timeout.
 */
static void
wcam_rear_eeprom_load(const struct wcam_rear_sensor *s)
{
	if (wcam_rear_eeprom_valid || s == NULL) {
		return;
	}
	bool ok = true;
	uint32_t fail_off = 0u;
	for (uint32_t off = 0u; off < WCAM_REAR_EEPROM_BYTES; ) {
		uint32_t chunk = WCAM_REAR_EEPROM_BYTES - off;
		if (chunk > 15u) {
			chunk = 15u;
		}
		bool read_ok = wcam_rear_reg_read_bytes(s, wcam_rear_cci, WCAM_REAR_EEPROM_SLAVE7,
		    (uint16_t)off, wcam_rear_eeprom + off, chunk);
		if (!read_ok) {
			read_ok = wcam_rear_reg_read_bytes(s, wcam_rear_cci, WCAM_REAR_EEPROM_SLAVE7,
			    (uint16_t)off, wcam_rear_eeprom + off, chunk);
		}
		if (!read_ok) {
			ok = false;
			fail_off = off;
			break;
		}
		off += chunk;
	}
	if (!ok) {
		if (!wcam_rear_eeprom_logged) {
			wcam_rear_eeprom_logged = true;
			say("eeprom: p24c256f read failed at %#x (cci=%u, non-fatal)\n",
			    fail_off, wcam_rear_cci ? 1u : 0u);
		}
		return;
	}
	wcam_rear_eeprom_valid = true;
	if (!wcam_rear_eeprom_logged) {
		wcam_rear_eeprom_logged = true;
		uint16_t macro_raw = wcam_rear_eeprom_u16_le(0x0092u);
		uint16_t inf_raw = wcam_rear_eeprom_u16_le(0x0094u);
		uint16_t mid_raw = wcam_rear_eeprom_u16_le(0x0096u);
		uint16_t pd_gw = wcam_rear_eeprom_u16_le(0x05e8u);
		uint16_t pd_gh = wcam_rear_eeprom_u16_le(0x05eau);
		uint16_t dcc_w = wcam_rear_eeprom_u16_le(0x05eeu);
		uint16_t dcc_h = wcam_rear_eeprom_u16_le(0x05f0u);
		say("eeprom: p24c256f %u B inf=%u(%#x) macro=%u(%#x) mid=%u pd_hdr=%ux%u dcc=%ux%u\n",
		    WCAM_REAR_EEPROM_BYTES, inf_raw >> 4, inf_raw, macro_raw >> 4, macro_raw,
		    mid_raw >> 4, pd_gw, pd_gh, dcc_w, dcc_h);
	}
}

static int
wcam_rear_eeprom_ioctl(struct annibale_camera_eeprom *req)
{
	if (req == NULL) {
		return EINVAL;
	}
	uint32_t req_off = req->offset;
	uint32_t req_len = req->length;
	bzero(req, sizeof(*req));
	req->offset = req_off;
	if (!wcam_rear_eeprom_valid) {
		return ENOENT;
	}
	req->total_bytes = WCAM_REAR_EEPROM_BYTES;
	req->flags = ANNIBALE_CAM_EEPROM_FLAG_VALID;
	if (req_off >= WCAM_REAR_EEPROM_BYTES || req_len == 0u) {
		req->length = 0u;
		return 0;
	}
	if (req_len > ANNIBALE_CAM_EEPROM_CHUNK) {
		req_len = ANNIBALE_CAM_EEPROM_CHUNK;
	}
	uint32_t avail = WCAM_REAR_EEPROM_BYTES - req_off;
	if (req_len > avail) {
		req_len = avail;
	}
	memcpy(req->data, wcam_rear_eeprom + req_off, req_len);
	req->length = req_len;
	return 0;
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
