/*
 * OnePlus 12 (waffle): where the battery gauge is, boot-arg qbg=1 (with buttons=1; qbg=2 the battery for iOS, below; included by
 * annibale_buttons.c, whose read channels it uses). Reads only.
 *
 * The phone's battery is measured by the PM8550B's QBG, the PMIC's own gauge, which the audio DSP's
 * power firmware reads behind pmic_glink; the HLOS device tree has no node for it (only the PMK8550
 * ADC channel pm8550b_vbat_sns_qbg, 0x78f). On the K90 annibale_battery.c reads a QBG at slave 2,
 * function 0x4c, through the read windows alone: voltage at 0xa0/0xa1 (195.3125 uV a count), current
 * at 0xa4/0xa5, a charge byte at 0xb0. Qualcomm's downstream pm8550b.dtsi has its QBG at 0x4f00.
 *
 * This survey lists every peripheral of slave 7 (the PM8550B) with its type and subtype, then reads
 * all 256 registers of the ones at functions 0x4a..0x4f and names every 16-bit little-endian value
 * that would be a battery voltage (3.4 to 4.6 V at 195.3125 uV a count) -- ColorOS said 4.082 V,
 * about 20900 counts, a few minutes before (2026-12-17). Nothing is reported to iOS from here.
 */

#define QBG_SLAVE               7u
#define QBG_COUNT_UV_NUM        1953125ull      /* 195.3125 uV a count, as annibale_battery.c */
#define QBG_COUNT_UV_DEN        10000ull

static void
qbg_dump(struct peripheral *p)
{
	uint8_t page[256];
	unsigned bad = 0, hits = 0;

	for (unsigned reg = 0; reg < 256; reg += 8) {
		if (spmi_read(p, (uint8_t)reg, &page[reg], 8) != NULL) {
			memset(&page[reg], 0xee, 8);
			bad++;
		}
	}
	for (unsigned reg = 0; reg < 256; reg += 16) {
		printf("qbg: %#x+%02x: %02x %02x %02x %02x %02x %02x %02x %02x  %02x %02x %02x %02x %02x %02x %02x %02x\n",
		    p->ppid, reg, page[reg], page[reg + 1], page[reg + 2], page[reg + 3], page[reg + 4], page[reg + 5],
		    page[reg + 6], page[reg + 7], page[reg + 8], page[reg + 9], page[reg + 10], page[reg + 11],
		    page[reg + 12], page[reg + 13], page[reg + 14], page[reg + 15]);
	}
	for (unsigned reg = 0; reg + 1 < 256; reg += 2) {
		uint32_t count = page[reg] | ((uint32_t)page[reg + 1] << 8);
		uint32_t mv = (uint32_t)((count * QBG_COUNT_UV_NUM) / QBG_COUNT_UV_DEN / 1000u);

		if (mv >= 3400 && mv <= 4600 && hits < 12) {
			hits++;
			printf("qbg: %#x+%02x/%02x = %u counts: %u mV if a QBG voltage\n", p->ppid, reg, reg + 1, count, mv);
		}
	}
	printf("qbg: %#x: %u of 32 reads failed, %u voltage-like words\n", p->ppid, bad, hits);
}

/*
 * qbg=2: the battery for iOS, from the QBG main peripheral (0x74f; type 0x0d subtype 0x05) that run 20's
 * survey found (2026-12-17). Its layout is not the one Qualcomm's SM8550 qti-qbg.c reads (0xa0 there is the
 * burst-average voltage; here 0xa0 read 0x1790, 1.17 V): the words from 0x80 to 0xc7 come in groups of
 * four, two voltages then currents, 0x8000 for "none". 0xb0..0xb7 read voltage, the same voltage, current,
 * the same current -- taken here as the last burst's averages. Units as qti-qbg.c: VBATT_1S_LSB 194.63 uV,
 * IBATT_10A_LSB 61.03 uA, Qualcomm's sign (more than 0 discharging). The first QBG_LOGGED samples log the
 * whole 0x80..0xcf block, so that a run can check which words move. The charge is estimated from the
 * voltage (a 4.48 V cell's open-circuit curve, corrected by the current through QBG_ESR_MOHM, then smoothed
 * over about four samples); the temperature
 * is not read yet and is given as 25 C.
 */
#define QBG_FUNCTION            0x4fu
#define QBG_VOLTAGE             0xb0u
#define QBG_CURRENT             0xb4u
#define QBG_NONE                0x8000u
#define QBG_UV_PER_COUNT_X100   19463u          /* 10 nV units */
#define QBG_UA_PER_COUNT_X100   6103            /* 10 nA units */
#define QBG_ESR_MOHM            500             /* fitted: run B4's samples fall 0.5 mV a reported mA (4157 mV at 6 mA, 4016 at 286) */
#define QBG_MV_MIN              2800            /* outside these a sample is not a battery's (B4's first read 1051 mV) */
#define QBG_MV_MAX              4600
#define QBG_PERIOD_S            5u
#define QBG_LOGGED              12u
#define QBG_DESIGN_UAH          5400000         /* the OnePlus 12's 5400 mAh */

static struct peripheral qbg_main = { .name = "the PM8550B's QBG", .ppid = 0x74f, .function = QBG_FUNCTION };

/*
 * The charger's state, as annibale_battery.c reads the K90's: run 20's survey found the PM8550B's charger
 * blocks at 0x725..0x72c (type 0x02, subtypes 0xa8..0xaf), 0x726 subtype 0xa9 as the K90's CHGR. Bits 2:0
 * of its BATTERY_CHARGER_STATUS_1 (0x06), smb5-reg.h's names: 0 inhibit, 1 trickle, 2 precharge,
 * 3 full-on, 4 taper, 5 terminate, 6 pause, 7 disable (the K90's DSP: 7 with no supply, 3/4/5 on a
 * computer). With the phone on a computer's port ColorOS said "USB powered" while the QBG read 0 mA, so
 * the current alone cannot tell (iOS showed no charger). The first reads and every change of the state
 * are logged with the status registers of all eight blocks, to check the layout on the phone.
 */
static struct peripheral qbg_chgr = { .name = "the PM8550B's charger", .ppid = 0x726, .function = 0x26 };
#define QBG_CHGR_QBAT2_PPID     0x725u
#define QBG_CHGR_QBAT2_SUBTYPE  0xa8u   /* PmicDxe 0x2db34 -> pm_scpq_driver_init (base 0x2500) */
#define QBG_CHGR_PPID           0x726u
#define QBG_CHGR_TYPE           0x02u
#define QBG_CHGR_SUBTYPE        0xa9u   /* PmicDxe 0x3cf9a (+0x0100 = 0x2600, SCPQ CHGR) */
#define QBG_CHGR_USB_PPID       0x729u
#define QBG_CHGR_USB_SUBTYPE    0xacu   /* PmicDxe 0x3d014 (+0x0400 = 0x2900, SCPQ USB) */
#define QBG_CHGR_STATUS_1       0x06u
#define QBG_CHGR_VALID_INPUT    0x80u   /* bit 7 of 0x2606: valid_input_power_source (PmicDxe 0x2a700/0x2789c) */
#define QBG_CHGR_ENABLE_CMD     0x46u   /* 0x2646: bit 0 = CHARGING_ENABLE_CMD (PmicDxe 0x2a624) */
#define QBG_CHGR_FV_CFG         0x58u   /* 0x2658: float voltage 3600 + 10*reg mV (PmicDxe 0x2a834) */
#define QBG_CHGR_FV_MIN         0x32u   /* 4100 mV signature bound */
#define QBG_CHGR_FV_MAX         0x64u   /* 4600 mV signature bound (observed 0x57 = 4470 mV) */
#define QBG_CHGR_WDOG_CFG       0x94u   /* 0x2694: mask 0xb3; bit0=en, bit1=en_on_plugin, bit7=bite_dis_chg */
#define QBG_CHGR_WDOG_TIME      0x95u   /* 0x2695: mask 0x1f; 0x1f = 32000 ms (PmicDxe 0x2ac74) */
#define QBG_CHGR_WDOG_PET       0x97u   /* 0x2697: bit 0 = BARK_BITE_WDOG_PET (PmicDxe 0x2ab0c) */
#define QBG_CHGR_USB_RT_STS     0x10u   /* 0x2910: bit 0 = USBIN_PLUGIN_RT_STS (PmicDxe 0x2b5f0/0x278b8) */
#define QBG_CHGR_DISABLE        7
#define QBG_SPMI_CH_WDATA0      0x10u
#define QBG_SPMI_OPC_EXT_WRITEL 0u
#define QBG_WDT_RECOVERY_COOL_S 60u

static struct peripheral qbg_chgr_blocks[8];    /* 0x725..0x72c, found once when the thread starts */

extern bool annibale_waffle_battmgr_poll(bool force);
extern bool annibale_waffle_battmgr_build_state(int32_t chgr_hw_state, int32_t curr_sign, uint32_t temp_cap_c,
    struct annibale_battery_state *out, int32_t *raw_temp_hundredths_out);

static struct {
	uint32_t    mode;               /* boot-arg waffle_chgr_wdt: 0=RO, 1=pet-only, 2=pet+bite recovery */
	bool        armed;              /* true only after all read-only PM8550B SCPQ signatures match */
	vm_offset_t write_ch;           /* single 4 KiB SPMI v7 APPS write page for PPID 0x726 (APID 634) */
	uint32_t    pets;
	uint32_t    recoveries;
	uint32_t    consec_errs;
	uint64_t    last_recovery_at;
} qbg_chgr_wdt;

/* Inverse of PmicDxe 0x2ac74 (pm_scpq_chgr_set_wdog_timeout): 5-bit code -> milliseconds (250..32000). */
static uint32_t
qbg_wdog_timeout_ms(uint8_t code)
{
	code &= 0x1fu;
	if (code <= 7u) {
		return ((uint32_t)code + 1u) * 250u;
	}
	if (code <= 11u) {
		return 2000u + ((uint32_t)code - 7u) * 500u;
	}
	if (code <= 23u) {
		return 4000u + ((uint32_t)code - 11u) * 1000u;
	}
	return 16000u + ((uint32_t)code - 23u) * 2000u;
}

static const char *
qbg_spmi_write_byte_once(vm_offset_t channel, uint8_t reg, uint8_t value)
{
	uint64_t start = mach_absolute_time(), interval;
	uint32_t status = 0;

	nanoseconds_to_absolutetime(READ_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	annibale_spmi_lock();
	wr(channel + QBG_SPMI_CH_WDATA0, value);
	wr(channel + CH_CMD, CMD_OPC(QBG_SPMI_OPC_EXT_WRITEL) | CMD_REG(reg));
	do {
		status = rd(channel + CH_STATUS);
	} while (!(status & STATUS_DONE) && mach_absolute_time() - start < interval);
	annibale_spmi_unlock();

	if (!(status & STATUS_DONE)) {
		return "write timeout";
	}
	if (status & STATUS_DENIED) {
		return "write denied";
	}
	if (status & STATUS_FAILURE) {
		return "write failed";
	}
	if (status & STATUS_DROPPED) {
		return "write dropped";
	}
	return NULL;
}

static const char *
qbg_spmi_write_byte(vm_offset_t channel, uint8_t reg, uint8_t value)
{
	const char *problem = NULL;

	for (unsigned tries = 0; tries < 3; tries++) {
		problem = qbg_spmi_write_byte_once(channel, reg, value);
		if (problem == NULL || strcmp(problem, "write dropped") != 0) {
			break;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	return problem;
}

/*
 * Verify read-only PM8550B SCPQ CHGR signatures (0x725=02/a8, 0x726=02/a9, EE0-owned write APID,
 * plausible FV_CFG at +0x58, valid WDOG_CFG/TIME/PET at +0x94..+0x97) before mapping the single
 * 4 KiB write channel for PPID 0x726. With waffle_chgr_wdt=0 (default), strictly read-only.
 */
static void
qbg_chgr_wdt_init(void)
{
	uint32_t mode = 0;
	uint8_t id25[2] = { 0, 0 }, id26[2] = { 0, 0 }, fv = 0, wdog[4] = { 0, 0, 0, 0 };

	memset(&qbg_chgr_wdt, 0, sizeof(qbg_chgr_wdt));
	if (!annibale_platform_is_waffle() || !qbg_chgr.found) {
		return;
	}
	(void)PE_parse_boot_argn("waffle_chgr_wdt", &mode, sizeof(mode));
	if (mode > 2u) {
		mode = 2u;
	}
	qbg_chgr_wdt.mode = mode;

	if (spmi_read(&qbg_chgr, QBG_CHGR_WDOG_CFG, wdog, 4) != NULL) {
		printf("qbg: wdt: failed to read %#x+94..97; leaving read-only\n", qbg_chgr.ppid);
		return;
	}
	if (mode == 0u) {
		printf("qbg: wdt: %#x+94=0x%02x +95=0x%02x (%u ms) +96=0x%02x +97=0x%02x; read-only (waffle_chgr_wdt=0)\n",
		    qbg_chgr.ppid, wdog[0], wdog[1], qbg_wdog_timeout_ms(wdog[1]), wdog[2], wdog[3]);
		return;
	}
	if (!qbg_chgr.exact || qbg_chgr.ppid != QBG_CHGR_PPID || qbg_chgr.owner != ARB_SYSTEM) {
		printf("qbg: wdt: %#x channel %u not exact EE0-owned (exact=%u owner=%u); refusing writes\n",
		    qbg_chgr.ppid, qbg_chgr.channel, qbg_chgr.exact, qbg_chgr.owner);
		return;
	}
	if (!qbg_chgr_blocks[0].found || !qbg_chgr_blocks[0].exact ||
	    qbg_chgr_blocks[0].ppid != QBG_CHGR_QBAT2_PPID ||
	    spmi_read(&qbg_chgr_blocks[0], REG_TYPE, id25, 2) != NULL ||
	    id25[0] != QBG_CHGR_TYPE || id25[1] != QBG_CHGR_QBAT2_SUBTYPE) {
		printf("qbg: wdt: %#x signature mismatch (0x%02x/0x%02x); refusing writes\n",
		    QBG_CHGR_QBAT2_PPID, id25[0], id25[1]);
		return;
	}
	if (spmi_read(&qbg_chgr, REG_TYPE, id26, 2) != NULL ||
	    id26[0] != QBG_CHGR_TYPE || id26[1] != QBG_CHGR_SUBTYPE) {
		printf("qbg: wdt: %#x signature mismatch (0x%02x/0x%02x); refusing writes\n",
		    QBG_CHGR_PPID, id26[0], id26[1]);
		return;
	}
	if (spmi_read(&qbg_chgr, QBG_CHGR_FV_CFG, &fv, 1) != NULL ||
	    fv < QBG_CHGR_FV_MIN || fv > QBG_CHGR_FV_MAX) {
		printf("qbg: wdt: %#x+58 FV_CFG=0x%02x outside expected PM8550B range [0x%02x..0x%02x]; refusing writes\n",
		    qbg_chgr.ppid, fv, QBG_CHGR_FV_MIN, QBG_CHGR_FV_MAX);
		return;
	}
	if ((wdog[0] & 0x83u) == 0 || (wdog[1] & 0x1fu) == 0 || (wdog[3] & 0xfeu) != 0) {
		printf("qbg: wdt: %#x+94..97 (%02x %02x %02x %02x) does not match armed PM8550B WDOG; refusing writes\n",
		    qbg_chgr.ppid, wdog[0], wdog[1], wdog[2], wdog[3]);
		return;
	}
	qbg_chgr_wdt.write_ch = ml_io_map(ARB_CHNLS_PHYS + 0x1000UL * qbg_chgr.channel, 0x1000);
	if (qbg_chgr_wdt.write_ch == 0) {
		printf("qbg: wdt: failed to map write channel %u for %#x\n", qbg_chgr.channel, qbg_chgr.ppid);
		return;
	}
	qbg_chgr_wdt.armed = true;
	printf("qbg: wdt: armed mode=%u on %#x (APID %u, FV=%u mV, +94=0x%02x, +95=0x%02x=%u ms); petting every %u s\n",
	    mode, qbg_chgr.ppid, qbg_chgr.channel, 3600u + 10u * (uint32_t)fv,
	    wdog[0], wdog[1], qbg_wdog_timeout_ms(wdog[1]), QBG_PERIOD_S);
}

static bool
qbg_chgr_wdt_pet_twice(uint8_t pet_orig)
{
	uint8_t val = (uint8_t)(pet_orig | 0x01u);
	const char *p1 = qbg_spmi_write_byte(qbg_chgr_wdt.write_ch, QBG_CHGR_WDOG_PET, val);
	const char *p2 = p1 == NULL ? qbg_spmi_write_byte(qbg_chgr_wdt.write_ch, QBG_CHGR_WDOG_PET, val) : p1;

	if (p2 != NULL) {
		qbg_chgr_wdt.consec_errs++;
		printf("qbg: wdt: pet %#x+%02x failed (%s, err #%u)\n",
		    qbg_chgr.ppid, QBG_CHGR_WDOG_PET, p2, qbg_chgr_wdt.consec_errs);
		if (qbg_chgr_wdt.consec_errs >= 3u) {
			qbg_chgr_wdt.armed = false;
			printf("qbg: wdt: disarmed after %u consecutive write errors\n", qbg_chgr_wdt.consec_errs);
		}
		return false;
	}
	qbg_chgr_wdt.consec_errs = 0;
	qbg_chgr_wdt.pets++;
	if (qbg_chgr_wdt.pets == 1u || (qbg_chgr_wdt.pets % 12u) == 0u) {
		printf("qbg: wdt: pet #%u on %#x+%02x ok\n", qbg_chgr_wdt.pets, qbg_chgr.ppid, QBG_CHGR_WDOG_PET);
	}
	return true;
}

static void
qbg_chgr_wdt_tick(int32_t chgr_state, bool supply_present)
{
	uint8_t wdog[4] = { 0, 0, 0, 0 };

	if (!qbg_chgr_wdt.armed || qbg_chgr_wdt.write_ch == 0) {
		return;
	}
	if (spmi_read(&qbg_chgr, QBG_CHGR_WDOG_CFG, wdog, 4) != NULL) {
		return;
	}
	if ((wdog[3] & 0xfeu) != 0) {
		qbg_chgr_wdt.armed = false;
		printf("qbg: wdt: unexpected reserved bits in %#x+%02x (0x%02x); disarmed\n",
		    qbg_chgr.ppid, QBG_CHGR_WDOG_PET, wdog[3]);
		return;
	}
	if ((wdog[0] & 0x03u) != 0) {
		(void)qbg_chgr_wdt_pet_twice(wdog[3]);
	}
	if (!qbg_chgr_wdt.armed || qbg_chgr_wdt.mode < 2u || chgr_state != QBG_CHGR_DISABLE || !supply_present) {
		return;
	}

	uint64_t now = mach_absolute_time(), cool_ticks = 0;
	nanoseconds_to_absolutetime((uint64_t)QBG_WDT_RECOVERY_COOL_S * NSEC_PER_SEC, &cool_ticks);
	if (qbg_chgr_wdt.last_recovery_at != 0 && now >= qbg_chgr_wdt.last_recovery_at &&
	    (now - qbg_chgr_wdt.last_recovery_at) < cool_ticks) {
		return;
	}
	uint8_t en = 0, st_after = 0;
	if (spmi_read(&qbg_chgr, QBG_CHGR_ENABLE_CMD, &en, 1) != NULL || (en & 0x01u) == 0) {
		return;
	}
	/* QcomChargerDxeLA 0x13740..0x13770: WDOG bite recovery toggles CHARGING_ENABLE_CMD (0x2646) 0 -> 1. */
	qbg_chgr_wdt.last_recovery_at = now;
	const char *p0 = qbg_spmi_write_byte(qbg_chgr_wdt.write_ch, QBG_CHGR_ENABLE_CMD, (uint8_t)(en & ~0x01u));
	if (p0 != NULL) {
		printf("qbg: wdt: bite recovery disable %#x+%02x failed (%s)\n", qbg_chgr.ppid, QBG_CHGR_ENABLE_CMD, p0);
		return;
	}
	delay_for_interval(20, NSEC_PER_MSEC);
	const char *p1 = qbg_spmi_write_byte(qbg_chgr_wdt.write_ch, QBG_CHGR_ENABLE_CMD, (uint8_t)(en | 0x01u));
	if (p1 != NULL) {
		printf("qbg: wdt: bite recovery re-enable %#x+%02x failed (%s)\n", qbg_chgr.ppid, QBG_CHGR_ENABLE_CMD, p1);
		return;
	}
	(void)qbg_chgr_wdt_pet_twice(0);
	delay_for_interval(20, NSEC_PER_MSEC);
	(void)spmi_read(&qbg_chgr, QBG_CHGR_STATUS_1, &st_after, 1);
	qbg_chgr_wdt.recoveries++;
	printf("qbg: wdt: bite recovery #%u toggled %#x+%02x (0->1); status_1 now 0x%02x (state %u)\n",
	    qbg_chgr_wdt.recoveries, qbg_chgr.ppid, QBG_CHGR_ENABLE_CMD, st_after, st_after & 7u);
}

static bool
qbg_chgr_usbin_present(uint8_t chgr_status)
{
	uint8_t usb_rt = 0;

	if ((chgr_status & QBG_CHGR_VALID_INPUT) == 0) {
		return false;
	}
	if (qbg_chgr_blocks[4].found && qbg_chgr_blocks[4].ppid == QBG_CHGR_USB_PPID &&
	    spmi_read(&qbg_chgr_blocks[4], QBG_CHGR_USB_RT_STS, &usb_rt, 1) == NULL) {
		return (usb_rt & 0x01u) != 0;
	}
	return false;
}

static void
qbg_chgr_dump(int32_t state)
{
	for (unsigned b = 0; b < 8; b++) {
		const struct peripheral *p = &qbg_chgr_blocks[b];
		uint8_t r[16];

		if (!p->found || spmi_read(p, 0x06, &r[0], 8) != NULL || spmi_read(p, 0x0e, &r[8], 8) != NULL) {
			continue;
		}
		printf("qbg: charger %d: %#x+06: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x  +10: %02x %02x %02x %02x %02x %02x\n",
		    state, p->ppid, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13],
		    r[14], r[15]);
		/*
		 * +40..+5f (reads only, 2026-12-18): where an SMB5-style charger keeps its watchdog (bark/bite configuration,
		 * the pet register) and its enables; charging stops 10-15 s after the loader hands over, before the ADSP is up.
		 */
		uint8_t w[32];
		if (spmi_read(p, 0x40, &w[0], 8) == NULL && spmi_read(p, 0x48, &w[8], 8) == NULL &&
		    spmi_read(p, 0x50, &w[16], 8) == NULL && spmi_read(p, 0x58, &w[24], 8) == NULL) {
			char line[3 * 32 + 1];

			for (unsigned i = 0; i < 32; i++) {
				snprintf(line + 3 * i, sizeof(line) - 3 * i, " %02x", w[i]);
			}
			printf("qbg: charger %d: %#x+40:%s\n", state, p->ppid, line);
		}
		/*
		 * +18..+1f and +60..+67 (reads only): cover PM8550B 0x728 watchdog enable/int (0x2819) and pet (0x2860).
		 */
		uint8_t x18[8], x60[8];
		bool ok18 = spmi_read(p, 0x18, x18, 8) == NULL;
		bool ok60 = spmi_read(p, 0x60, x60, 8) == NULL;
		if (ok18 || ok60) {
			printf("qbg: charger %d: %#x", state, p->ppid);
			if (ok18) {
				printf("+18: %02x %02x %02x %02x %02x %02x %02x %02x",
				    x18[0], x18[1], x18[2], x18[3], x18[4], x18[5], x18[6], x18[7]);
			}
			if (ok60) {
				printf("%s+60: %02x %02x %02x %02x %02x %02x %02x %02x", ok18 ? "  " : "",
				    x60[0], x60[1], x60[2], x60[3], x60[4], x60[5], x60[6], x60[7]);
			}
			printf("\n");
		}
		/*
		 * +90..+9f (reads only): PmicDxe SCPQ CHGR (0x726) WDOG_CFG (+94), WDOG_TIME (+95), WDOG_PET (+97)
		 * and MISC (0x72c) extended registers (+99/+9a).
		 */
		if (p->ppid == QBG_CHGR_PPID || p->ppid == 0x72cu) {
			uint8_t x90[8], x98[8];
			bool ok90 = spmi_read(p, 0x90, x90, 8) == NULL;
			bool ok98 = spmi_read(p, 0x98, x98, 8) == NULL;
			if (ok90 || ok98) {
				printf("qbg: charger %d: %#x", state, p->ppid);
				if (ok90) {
					printf("+90: %02x %02x %02x %02x %02x %02x %02x %02x",
					    x90[0], x90[1], x90[2], x90[3], x90[4], x90[5], x90[6], x90[7]);
				}
				if (ok98) {
					printf("%s+98: %02x %02x %02x %02x %02x %02x %02x %02x", ok90 ? "  " : "",
					    x98[0], x98[1], x98[2], x98[3], x98[4], x98[5], x98[6], x98[7]);
				}
				printf("\n");
			}
		}
	}
}

/*
 * open-circuit mV for 100, 90, ..., 0 %: a 4.48 V cell's shape, fitted to readings of ColorOS's own gauge
 * (2026-12-17: 4072 mV here with ColorOS at 70 %, then 4175..4220 mV with it at 84 % while charging; run V1,
 * 3783 mV open circuit with ColorOS at 33 % a minute before, where the first table said 21 %)
 */
static const uint16_t qbg_ocv[11] = { 4420, 4290, 4160, 4060, 3970, 3890, 3830, 3775, 3725, 3660, 3400 };

/*
 * The figure iOS shows. The estimate follows the voltage, and the voltage sags under load while the current
 * that QBG gives is its last burst's (run V1: -10 mA with the processors at 2.9 GHz), so the estimate falls
 * when the screen is used and climbs back when it rests (the battery icon went 22, 19, 20). It is smoothed
 * over about eight samples, and the figure shown only falls while discharging and only rises while charging,
 * by at most QBG_STEP_HUNDREDTHS a sample (1.2 % a minute, more than heavy use takes).
 */
#define QBG_STEP_HUNDREDTHS     10

static int32_t
qbg_percent_hundredths(int32_t mv)
{
	if (mv >= qbg_ocv[0]) {
		return 10000;
	}
	for (unsigned i = 1; i < 11; i++) {
		if (mv >= qbg_ocv[i]) {
			int32_t hi = qbg_ocv[i - 1], lo = qbg_ocv[i];
			return (int32_t)(10 - i) * 1000 + (mv - lo) * 1000 / (hi - lo);
		}
	}
	return 0;
}

static void
qbg_battery_thread(__unused void *parameter, __unused wait_result_t result)
{
	struct annibale_battery_state state;
	uint8_t block[0x50];
	unsigned samples = 0, failed = 0, bm_logs = 0;
	int32_t smooth = -1, shown = -1;        /* hundredths of a percent */
	int32_t chgr_last = -2;
	unsigned chgr_logged = 0;
	uint32_t battmgr_mode = 0, battmgr_tempcap = 0;
	int32_t battmgr_curr_sign = -1;
	bool using_battmgr = false;

	(void)PE_parse_boot_argn("waffle_battmgr", &battmgr_mode, sizeof(battmgr_mode));
	(void)PE_parse_boot_argn("waffle_battmgr_curr_sign", &battmgr_curr_sign, sizeof(battmgr_curr_sign));
	(void)PE_parse_boot_argn("waffle_battmgr_tempcap", &battmgr_tempcap, sizeof(battmgr_tempcap));
	if (battmgr_curr_sign != 1) {
		battmgr_curr_sign = -1;
	}

	for (;; delay_for_interval(QBG_PERIOD_S, NSEC_PER_SEC)) {
		int32_t chgr = -1;
		uint8_t chgr_status = 0;
		bool usbin_hw = false;

		if (qbg_chgr.found && spmi_read(&qbg_chgr, QBG_CHGR_STATUS_1, &chgr_status, 1) == NULL) {
			chgr = chgr_status & 7;
			usbin_hw = qbg_chgr_usbin_present(chgr_status);
		}
		qbg_chgr_wdt_tick(chgr, usbin_hw);
		if (qbg_chgr.found && spmi_read(&qbg_chgr, QBG_CHGR_STATUS_1, &chgr_status, 1) == NULL) {
			chgr = chgr_status & 7;
			usbin_hw = qbg_chgr_usbin_present(chgr_status);
			if (chgr != chgr_last || chgr_logged < 2) {
				chgr_logged++;
				printf("qbg: charger state %d (status 0x%02x, usbin %u), %s\n", chgr, chgr_status,
				    usbin_hw ? 1u : 0u, (chgr != QBG_CHGR_DISABLE || usbin_hw) ? "a supply on the port" : "no supply");
				if (chgr_logged <= 6) {
					qbg_chgr_dump(chgr);
				}
				chgr_last = chgr;
			}
		}

		if (battmgr_mode != 0u) {
			struct annibale_battery_state bm_state;
			int32_t raw_temp = 0;

			(void)annibale_waffle_battmgr_poll(false);
			if (annibale_waffle_battmgr_build_state(chgr, battmgr_curr_sign, battmgr_tempcap,
			    &bm_state, &raw_temp)) {
				smooth = bm_state.percent_hundredths;
				shown = bm_state.percent_hundredths;
				annibale_battery_report(&bm_state);
				if (!using_battmgr || (bm_logs % 6u) == 0u) {
					int32_t tmag = raw_temp < 0 ? -raw_temp : raw_temp;
					printf("qbg: battmgr%s: %d.%02d%%, %d mV, %d mA, %s%d.%02d C, ext=%d st=%d usb=%d (%d mV, %d mA)\n",
					    !using_battmgr ? " (active)" : "",
					    bm_state.percent_hundredths / 100, bm_state.percent_hundredths % 100,
					    bm_state.voltage_uv / 1000, bm_state.current_ua / 1000,
					    raw_temp < 0 ? "-" : "", tmag / 100, tmag % 100,
					    bm_state.external, bm_state.status, bm_state.usb_type,
					    bm_state.usb_voltage_uv / 1000, bm_state.usb_current_ua / 1000);
				}
				using_battmgr = true;
				bm_logs++;
				continue;
			}
			if (using_battmgr) {
				using_battmgr = false;
				printf("qbg: battmgr: telemetry stale/invalid, falling back to QBG\n");
			}
		}

		const char *problem = NULL;
		for (unsigned r = 0; r < sizeof(block) && problem == NULL; r += 8) {
			problem = spmi_read(&qbg_main, (uint8_t)(0x80 + r), &block[r], 8);
		}
		if (problem != NULL) {
			if (failed++ < 5) {
				printf("qbg: battery: the read failed (%s)\n", problem);
			}
			continue;
		}
		uint32_t vraw = block[QBG_VOLTAGE - 0x80] | ((uint32_t)block[QBG_VOLTAGE - 0x80 + 1] << 8);
		uint32_t iraw = block[QBG_CURRENT - 0x80] | ((uint32_t)block[QBG_CURRENT - 0x80 + 1] << 8);
		if (vraw == QBG_NONE || vraw == 0) {
			if (failed++ < 5) {
				printf("qbg: battery: no voltage in %#x+%02x (%#x)\n", qbg_main.ppid, QBG_VOLTAGE, vraw);
			}
			continue;
		}
		int32_t uv = (int32_t)(((uint64_t)vraw * QBG_UV_PER_COUNT_X100) / 100u);
		int32_t discharge_ua = iraw == QBG_NONE ? 0 : (int32_t)(int16_t)iraw * QBG_UA_PER_COUNT_X100 / 100;
		int32_t ocv_mv = uv / 1000 + discharge_ua / 1000 * QBG_ESR_MOHM / 1000;

		if (uv / 1000 < QBG_MV_MIN || uv / 1000 > QBG_MV_MAX) {
			if (failed++ < 5) {
				printf("qbg: battery: %d mV is no battery's: sample skipped\n", uv / 1000);
			}
			continue;
		}
		bool charging = discharge_ua < -20000;          /* taking more than 20 mA: something supplies it */
		bool external = charging || usbin_hw;
		if (chgr >= 0) {
			external = chgr != QBG_CHGR_DISABLE || external;
			charging = (chgr >= 1 && chgr <= 4) || charging;
		}

		smooth = smooth < 0 ? qbg_percent_hundredths(ocv_mv) : (7 * smooth + qbg_percent_hundredths(ocv_mv)) / 8;
		if (shown < 0) {
			shown = smooth;
		} else if (samples < 24 || (charging ? smooth > shown : smooth < shown)) {
			/* (both ways for the first two minutes: the first sample may be taken while booting under load) */
			int32_t step = smooth - shown;

			shown += step > QBG_STEP_HUNDREDTHS ? QBG_STEP_HUNDREDTHS :
			    step < -QBG_STEP_HUNDREDTHS ? -QBG_STEP_HUNDREDTHS : step;
		}

		memset(&state, 0, sizeof(state));
		state.size = sizeof(state);
		state.percent_hundredths = shown;
		state.voltage_uv = uv;
		state.current_ua = -discharge_ua;
		state.temperature_hundredths = 2500;
		state.present = 1;
		state.external = external;
		state.status = !external ? 2 : charging ? 1 : shown >= 10000 ? 4 : 3;
		state.usb_type = external ? 1 : 0;
		state.design_uah = QBG_DESIGN_UAH;
		state.full_uah = QBG_DESIGN_UAH;
		state.charge_uah = (int32_t)((int64_t)QBG_DESIGN_UAH * state.percent_hundredths / 10000);
		annibale_battery_report(&state);

		if (samples++ < QBG_LOGGED) {
			printf("qbg: battery: %d mV, %d mA discharging, about %d.%02d %% (open circuit %d mV)\n", uv / 1000,
			    discharge_ua / 1000, state.percent_hundredths / 100, state.percent_hundredths % 100, ocv_mv);
			for (unsigned r = 0; r < sizeof(block); r += 16) {
				printf("qbg: battery: +%02x: %04x %04x %04x %04x  %04x %04x %04x %04x\n", 0x80 + r,
				    block[r] | block[r + 1] << 8, block[r + 2] | block[r + 3] << 8, block[r + 4] | block[r + 5] << 8,
				    block[r + 6] | block[r + 7] << 8, block[r + 8] | block[r + 9] << 8, block[r + 10] | block[r + 11] << 8,
				    block[r + 12] | block[r + 13] << 8, block[r + 14] | block[r + 15] << 8);
			}
		}
	}
}

static void
qbg_battery_start(uint32_t channels)
{
	uint8_t id[2] = { 0, 0 };
	thread_t thread;

	find_channel(&qbg_main, channels);
	if (!qbg_main.found || !qbg_main.exact) {
		printf("qbg: battery: no channel for %#x: no battery\n", qbg_main.ppid);
		return;
	}
	if (spmi_read(&qbg_main, REG_TYPE, id, 2) != NULL || id[0] != 0x0d) {
		printf("qbg: battery: %#x is type %#x subtype %#x, not the QBG: no battery\n", qbg_main.ppid, id[0], id[1]);
		return;
	}
	for (unsigned b = 0; b < 8; b++) {
		qbg_chgr_blocks[b] = qbg_chgr;
		qbg_chgr_blocks[b].ppid = (uint16_t)(0x725 + b);
		qbg_chgr_blocks[b].function = (uint8_t)(0x25 + b);
		find_channel(&qbg_chgr_blocks[b], channels);
		if (!qbg_chgr_blocks[b].exact) {
			qbg_chgr_blocks[b].found = false;
		}
	}
	qbg_chgr = qbg_chgr_blocks[1];
	if (qbg_chgr.found && (spmi_read(&qbg_chgr, REG_TYPE, id, 2) != NULL || id[0] != 0x02 || id[1] != 0xa9)) {
		printf("qbg: %#x is type %#x subtype %#x, not the charger: its state is not read\n", qbg_chgr.ppid, id[0], id[1]);
		qbg_chgr.found = false;
	}
	if (qbg_chgr_blocks[4].found &&
	    (spmi_read(&qbg_chgr_blocks[4], REG_TYPE, id, 2) != NULL ||
	     id[0] != QBG_CHGR_TYPE || id[1] != QBG_CHGR_USB_SUBTYPE)) {
		qbg_chgr_blocks[4].found = false;
	}
	qbg_chgr_wdt_init();
	printf("qbg: battery: reading the QBG every %u s%s\n", QBG_PERIOD_S,
	    qbg_chgr.found ? ", and the charger's state" : "");
	if (kernel_thread_start(qbg_battery_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

static void
qbg_survey(uint32_t channels)
{
	uint32_t asked = 0, seen = 0;

	if (!annibale_platform_is_waffle() || !PE_parse_boot_argn("qbg", &asked, sizeof(asked)) || asked == 0) {
		return;
	}
	if (asked == 2) {
		qbg_battery_start(channels);
		return;
	}
	printf("qbg: the peripherals of slave %u (PM8550B), read only\n", QBG_SLAVE);
	for (uint32_t n = 0; n < channels; n++) {
		uint32_t map = rd(arb_core + APID_MAP(n)), ppid = (map >> 8) & 0xfff;
		struct peripheral p = { .name = "a PM8550B peripheral" };
		uint8_t id[2] = { 0, 0 };
		const char *problem;

		if (map == 0 || (ppid >> 8) != QBG_SLAVE) {
			continue;
		}
		p.ppid = (uint16_t)ppid;
		p.function = (uint8_t)ppid;
		p.channel = (uint16_t)n;
		p.found = true;
		problem = spmi_read(&p, REG_TYPE, id, 2);
		seen++;
		printf("qbg: channel %u: %#05x type %#04x subtype %#04x, written by system %u%s%s\n", n, ppid, id[0], id[1],
		    rd(arb_cnfg + APID_OWNER(n)) & 7, problem ? ": " : "", problem ? problem : "");
		if (problem == NULL && p.function >= 0x4a && p.function <= 0x4f) {
			qbg_dump(&p);
		}
	}
	printf("qbg: %u peripherals of slave %u\n", seen, QBG_SLAVE);
}
