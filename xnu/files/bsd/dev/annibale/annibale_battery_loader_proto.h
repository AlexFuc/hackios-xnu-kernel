/*
 * The loader's battery page (xnuloader/loader_02_platform_cpu_ufs_survey.inc, struct loader_battery)
 * and its conversion into the kernel's battery state. Free of kernel headers so that
 * tools/tests/waffle-battery-loader.fixture.c can run it on a build machine; the includer provides
 * <stdint.h>/<stdbool.h> and struct annibale_battery_state (sys/annibale_input.h).
 */
#ifndef ANNIBALE_BATTERY_LOADER_PROTO_H
#define ANNIBALE_BATTERY_LOADER_PROTO_H

#define LOADER_BATTERY_MAGIC            0x21545441424e4e41ULL /* "ANNBATT!" */
#define LOADER_BATTERY_VERSION          1
#define LOADER_BATTERY_VALID            (1u << 0)
#define LOADER_BATTERY_PRESENT          (1u << 1)
#define LOADER_BATTERY_CHARGER_PRESENT  (1u << 2)
#define LOADER_BATTERY_VOLTAGE_VALID    (1u << 3)
#define LOADER_BATTERY_CHARGING         (1u << 4)
#define LOADER_BATTERY_SOC_ESTIMATED    (1u << 5)

struct loader_battery {
	uint64_t magic;
	uint32_t version, size;
	uint32_t sequence;              /* odd while the loader writes */
	uint32_t flags;
	int32_t soc_percent;
	int32_t voltage_mv;
	int32_t current_ma;
	int32_t temperature_c;
	uint32_t charger_action;
	uint32_t polls;
	uint32_t failures;
	uint32_t reserved;
};
_Static_assert(sizeof(struct loader_battery) == 56, "the loader's layout");

#define BATTERY_HOT_C                   45      /* the warning only; the charger firmware has its own limits */

/* Linux POWER_SUPPLY_STATUS_*, as struct annibale_battery_state takes them */
#define BATTERY_STATUS_CHARGING         1
#define BATTERY_STATUS_DISCHARGING      2
#define BATTERY_STATUS_NOT_CHARGING     3
#define BATTERY_STATUS_FULL             4

static inline bool
battery_loader_too_hot(const struct loader_battery *b)
{
	return b->temperature_c >= BATTERY_HOT_C && b->temperature_c < 120;
}

/* false when the page says nothing usable yet */
static inline bool
battery_loader_convert(const struct loader_battery *b, int32_t current_sign, uint32_t design_mah,
    struct annibale_battery_state *s)
{
	int32_t soc = b->soc_percent;
	bool plugged = (b->flags & LOADER_BATTERY_CHARGER_PRESENT) != 0;

	if (b->magic != LOADER_BATTERY_MAGIC || (b->flags & LOADER_BATTERY_VALID) == 0 || soc < 0) {
		return false;
	}
	if (soc > 100) {
		soc = 100;
	}
	*s = (struct annibale_battery_state){ 0 };
	s->size = sizeof(*s);
	s->percent_hundredths = soc * 100;
	s->voltage_uv = (b->flags & LOADER_BATTERY_VOLTAGE_VALID) ? b->voltage_mv * 1000 : 0;
	s->current_ua = b->current_ma * 1000 * (current_sign < 0 ? -1 : 1);
	s->temperature_hundredths = (b->temperature_c > -100 && b->temperature_c < 150) ? b->temperature_c * 100 : 2500;
	s->present = (b->flags & LOADER_BATTERY_PRESENT) != 0 || (b->flags & LOADER_BATTERY_VOLTAGE_VALID) != 0;
	s->external = plugged;
	if (!plugged) {
		s->status = BATTERY_STATUS_DISCHARGING;
	} else if (soc >= 100) {
		s->status = BATTERY_STATUS_FULL;
	} else if (b->flags & LOADER_BATTERY_CHARGING) {
		s->status = BATTERY_STATUS_CHARGING;
	} else {
		s->status = BATTERY_STATUS_NOT_CHARGING;
	}
	s->design_uah = design_mah > 0 && design_mah < 20000 ? (int32_t)design_mah * 1000 : 0;
	s->charge_uah = s->design_uah ? (int32_t)((int64_t)s->design_uah * soc / 100) : 0;
	s->full_uah = s->design_uah;
	s->usb_type = plugged ? 2 : 0;  /* a charger; the loader does not tell a computer's port apart */
	return true;
}

#endif /* ANNIBALE_BATTERY_LOADER_PROTO_H */
