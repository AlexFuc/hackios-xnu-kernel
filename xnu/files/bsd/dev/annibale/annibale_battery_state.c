/*
 * The battery state the kernel publishes. A battery driver hands its readings to
 * annibale_battery_report(), which keeps the state for the kern.annibale.battery_* sysctls
 * and passes it on to iokit/Kernel/AnnibaleBattery.cpp.
 */
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/annibale_input.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

static int battery_soc_percent = -1, battery_voltage_mv = -1, battery_current_ma;
static int battery_temperature_c = -273, battery_present, battery_charger_present;
static int battery_charging, battery_soc_estimated, battery_charger_action = -1;

/* for others in the kernel (the flashlight's thermal guard): -273 while it is not known */
int
annibale_battery_temperature(void)
{
	return battery_temperature_c;
}

SYSCTL_NODE(_kern, OID_AUTO, annibale, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "annibale phone bits");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_soc, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_percent, 0, "battery state of charge, 0..100 percent, or -1 if unknown");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_voltage_mv, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_voltage_mv, 0, "battery voltage in millivolts, or -1 if unknown");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_current_ma, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_current_ma, 0, "gauge current in milliamps");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_temperature_c, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_temperature_c, 0, "BQ27Z561 temperature rounded to degrees Celsius");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_present, 0, "1 if a battery sample is available");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_charger_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_present, 0, "1 when an external supply is detected");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_charging, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charging, 0, "1 while an attached charger is charging a non-full battery");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_soc_estimated, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_estimated, 0, "1 only when SOC had to be estimated from voltage");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_charger_action, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_action, 0, "last Qualcomm charger action, for diagnostics");

/* Optional gauge words retain their last measured values across a partial read. */
static int battery_full_uah, battery_design_uah, battery_cycles, battery_cycles_known;
static struct annibale_battery_state battery_snapshot;
static uint32_t battery_snapshot_seq;
static int battery_snapshot_valid;

SYSCTL_INT(_kern_annibale, OID_AUTO, battery_full_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_full_uah, 0, "the battery's full charge as the fuel gauge has learnt it, in uAh (0 if unknown)");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_design_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_design_uah, 0, "the battery's charge as designed, in uAh (0 if unknown)");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_cycles, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_cycles, 0, "the battery's charge cycles (0 if unknown)");
SYSCTL_INT(_kern_annibale, OID_AUTO, battery_from_dsp, CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, "legacy battery source flag; gauge readings are collected on the application processor");

extern void AnnibaleBatteryReport(const void *state, unsigned size);     /* iokit/Kernel/AnnibaleBattery.cpp */
bool annibale_battery_get_snapshot(void *out, unsigned size);

bool
annibale_battery_get_snapshot(void *out, unsigned size)
{
	struct annibale_battery_state copy;

	if (out == NULL || size != sizeof(struct annibale_battery_state)) {
		return false;
	}
	if (!__atomic_load_n(&battery_snapshot_valid, __ATOMIC_ACQUIRE)) {
		return false;
	}
	for (unsigned attempt = 0; attempt < 8u; attempt++) {
		uint32_t s1 = __atomic_load_n(&battery_snapshot_seq, __ATOMIC_ACQUIRE);
		if ((s1 & 1u) != 0) {
			continue;
		}
		copy = battery_snapshot;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		uint32_t s2 = __atomic_load_n(&battery_snapshot_seq, __ATOMIC_RELAXED);
		if (s1 == s2) {
			memcpy(out, &copy, sizeof(copy));
			return true;
		}
	}
	return false;
}

void
annibale_battery_report(const struct annibale_battery_state *b)
{
	int percent = (b->percent_hundredths + 50) / 100;

	battery_soc_percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	battery_voltage_mv = b->voltage_uv / 1000;
	battery_current_ma = b->current_ua / 1000;
	battery_temperature_c = (b->temperature_hundredths + (b->temperature_hundredths < 0 ? -50 : 50)) / 100;
	battery_present = b->present != 0;
	battery_charger_present = b->external != 0;
	battery_charging = b->status == 1;      /* POWER_SUPPLY_STATUS_CHARGING */
	battery_soc_estimated = 0;
	battery_charger_action = b->status;
	if (b->full_uah > 0) {
		battery_full_uah = b->full_uah;
	}
	if (b->design_uah > 0) {
		battery_design_uah = b->design_uah;
	}
	if (b->cycles > 0 || (b->cycles == 0 && b->cycles_valid)) {
		battery_cycles_known = 1;
		battery_cycles = b->cycles;
	}
	{
		uint32_t seq = __atomic_load_n(&battery_snapshot_seq, __ATOMIC_RELAXED);
		__atomic_store_n(&battery_snapshot_seq, seq + 1u, __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_RELEASE);
		battery_snapshot = *b;
		if (battery_snapshot.full_uah <= 0 && battery_full_uah > 0) {
			battery_snapshot.full_uah = battery_full_uah;
		}
		if (battery_snapshot.design_uah <= 0 && battery_design_uah > 0) {
			battery_snapshot.design_uah = battery_design_uah;
		}
		if (battery_cycles_known) {
			battery_snapshot.cycles = battery_cycles;
			battery_snapshot.cycles_valid = 1;
		}
		__atomic_store_n(&battery_snapshot_seq, seq + 2u, __ATOMIC_RELEASE);
		__atomic_store_n(&battery_snapshot_valid, 1u, __ATOMIC_RELEASE);
	}
	AnnibaleBatteryReport(b, sizeof(*b));
}

/*
 * Waffle-only clean switch back to Android/ColorOS on the other A/B slot:
 * SwitchToColorOS.app (running as mobile uid 501) writes magic 0x434f4c4f ('COLO')
 * to kern.annibale_switch_android. We save /private/var and stop subsystems cleanly
 * on a worker thread_call, then return to xnuloader with LOADER_INTENT_ANDROID so
 * xnuloader switches slots via slot_set_active_other() and reboots straight into ColorOS.
 */
extern bool annibale_platform_is_waffle(void);
extern void loader_prepare_orderly_return(void);
extern void loader_return_for_android(void);

#define ANNIBALE_SWITCH_ANDROID_MAGIC   0x434f4c4fu     /* 'COLO' */

static uint32_t switch_android_in_progress;

static void
switch_android_worker(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	printf("\n--- kern.annibale_switch_android: saving state and returning to loader for ColorOS ---\n");
	loader_prepare_orderly_return();
	loader_return_for_android();
}

static int
annibale_switch_android_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	if (!annibale_platform_is_waffle()) {
		return ENOTSUP;
	}
	uint32_t current = __atomic_load_n(&switch_android_in_progress, __ATOMIC_ACQUIRE);
	uint32_t value = current;
	int changed = 0;
	int error = sysctl_io_number(req, (long long)current, sizeof(value), &value, &changed);

	if (error != 0 || !changed) {
		return error;
	}
	if (value != ANNIBALE_SWITCH_ANDROID_MAGIC) {
		return EINVAL;
	}
	if (__atomic_exchange_n(&switch_android_in_progress, 1u, __ATOMIC_ACQ_REL) != 0) {
		return EBUSY;
	}
	thread_call_t call = thread_call_allocate(switch_android_worker, NULL);
	if (call == NULL) {
		__atomic_store_n(&switch_android_in_progress, 0u, __ATOMIC_RELEASE);
		return ENOMEM;
	}
	uint64_t deadline = 0;
	clock_interval_to_deadline(100, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(call, deadline);
	return 0;
}

SYSCTL_PROC(_kern, OID_AUTO, annibale_switch_android,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, annibale_switch_android_sysctl, "IU",
    "Waffle only: write 0x434f4c4f ('COLO') to cleanly return to xnuloader and boot ColorOS");
