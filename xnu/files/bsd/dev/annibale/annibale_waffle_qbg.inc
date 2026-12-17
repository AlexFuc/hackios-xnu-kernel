/*
 * OnePlus 12 (waffle): where the battery gauge is, boot-arg qbg=1 (with buttons=1; included by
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

static void
qbg_survey(uint32_t channels)
{
	uint32_t asked = 0, seen = 0;

	if (!annibale_platform_is_waffle() || !PE_parse_boot_argn("qbg", &asked, sizeof(asked)) || asked == 0) {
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
