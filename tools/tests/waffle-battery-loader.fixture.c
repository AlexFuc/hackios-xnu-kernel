/*
 * Host test of the OnePlus 12 battery page conversion
 * (xnu/files/bsd/dev/annibale/annibale_battery_loader_proto.h):
 *   cc -std=c11 -Wall -Wextra -Werror -o /tmp/batt tools/tests/waffle-battery-loader.fixture.c && /tmp/batt
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>

/* as in xnu/files/bsd/sys/annibale_input.h */
struct annibale_battery_state {
	uint32_t size;
	int32_t percent_hundredths, voltage_uv, current_ua, temperature_hundredths;
	int32_t present, external, status;
	int32_t charge_uah, full_uah, design_uah, cycles;
	int32_t usb_type, usb_voltage_uv, usb_current_ua;
};

#include "../../xnu/files/bsd/dev/annibale/annibale_battery_loader_proto.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static struct loader_battery
page(uint32_t flags, int soc, int mv, int ma, int c)
{
	return (struct loader_battery){ .magic = LOADER_BATTERY_MAGIC, .version = LOADER_BATTERY_VERSION,
		.size = sizeof(struct loader_battery), .flags = flags, .soc_percent = soc, .voltage_mv = mv,
		.current_ma = ma, .temperature_c = c, .polls = 1 };
}

int
main(void)
{
	struct annibale_battery_state s;
	struct loader_battery b;

	/* the loader's layout, field by field (xnuloader struct loader_battery) */
	CHECK(offsetof(struct loader_battery, sequence) == 16);
	CHECK(offsetof(struct loader_battery, soc_percent) == 24);
	CHECK(offsetof(struct loader_battery, temperature_c) == 36);
	CHECK(offsetof(struct loader_battery, polls) == 44);

	b = page(LOADER_BATTERY_VALID | LOADER_BATTERY_PRESENT | LOADER_BATTERY_VOLTAGE_VALID, 63, 3950, -420, 31);
	CHECK(battery_loader_convert(&b, 1, 5400, &s));
	CHECK(s.size == sizeof(s) && s.percent_hundredths == 6300 && s.voltage_uv == 3950000);
	CHECK(s.current_ua == -420000 && s.temperature_hundredths == 3100);
	CHECK(s.present == 1 && s.external == 0 && s.status == BATTERY_STATUS_DISCHARGING);
	CHECK(s.design_uah == 5400000 && !s.charge_uah && !s.full_uah && !s.cycles && s.usb_type == 0);
	CHECK(battery_loader_convert(&b, 1, 0, &s) && !s.design_uah && !s.full_uah && !s.charge_uah);
	CHECK(battery_loader_convert(&b, -1, 5400, &s) && s.current_ua == 420000);

	b = page(LOADER_BATTERY_VALID | LOADER_BATTERY_PRESENT | LOADER_BATTERY_CHARGER_PRESENT |
	    LOADER_BATTERY_CHARGING, 80, 4100, 1500, 33);
	CHECK(battery_loader_convert(&b, 1, 5400, &s));
	CHECK(s.external == 1 && s.status == BATTERY_STATUS_CHARGING && s.usb_type == 2 && s.voltage_uv == 0);

	b = page(LOADER_BATTERY_VALID | LOADER_BATTERY_CHARGER_PRESENT, 100, 4400, 0, 30);
	CHECK(battery_loader_convert(&b, 1, 5400, &s) && s.status == BATTERY_STATUS_FULL);
	b = page(LOADER_BATTERY_VALID | LOADER_BATTERY_CHARGER_PRESENT, 50, 4000, 0, 30);
	CHECK(battery_loader_convert(&b, 1, 5400, &s) && s.status == BATTERY_STATUS_NOT_CHARGING);
	b = page(LOADER_BATTERY_VALID, 130, 4400, 0, -273);
	CHECK(battery_loader_convert(&b, 1, 5400, &s) && s.percent_hundredths == 10000 && s.temperature_hundredths == 2500);

	/* nothing usable yet */
	b = page(0, 50, 4000, 0, 30);
	CHECK(!battery_loader_convert(&b, 1, 5400, &s));
	b = page(LOADER_BATTERY_VALID, -1, 4000, 0, 30);
	CHECK(!battery_loader_convert(&b, 1, 5400, &s));
	b = page(LOADER_BATTERY_VALID, 50, 4000, 0, 30);
	b.magic = 0;
	CHECK(!battery_loader_convert(&b, 1, 5400, &s));

	b = page(LOADER_BATTERY_VALID, 50, 4000, 0, 46);
	CHECK(battery_loader_too_hot(&b));
	b.temperature_c = 44;
	CHECK(!battery_loader_too_hot(&b));
	b.temperature_c = -273;
	CHECK(!battery_loader_too_hot(&b));

	printf(failures ? "%d FAILED\n" : "all passed\n", failures);
	return failures != 0;
}
