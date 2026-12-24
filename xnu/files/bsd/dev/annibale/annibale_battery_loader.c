/*
 * The OnePlus 12's battery (waffle, SM8650), as the loader reads it through Qualcomm's UEFI charger
 * drivers, for the power source iOS reads (iokit/Kernel/AnnibaleBattery.cpp).
 *
 * On this phone the battery is not on a bus the application processor reads: the fuel gauge and the
 * charger belong to the audio DSP's power firmware, behind pmic_glink. UEFI never exits under this
 * kernel, and its QcomChargerDxeLA and ChargerExDxe (both in this phone's UEFI build) keep talking to
 * that firmware. With battery=1 on its command line the loader (xnuloader, charger_start/charger_poll)
 * asks them every 5 seconds, from core 0, for the battery's presence, the charger's, the voltage, the
 * state of charge, the current and the temperature -- read-only queries, no charging action, no limit
 * written -- and leaves the answers in a page whose address it gives as battery_shared_pa=. This file
 * only reads that page. Nothing here talks to the charger.
 *
 * The page is struct loader_battery of xnuloader/loader_02_platform_cpu_ufs_survey.inc, written with a
 * sequence count around every update (odd while it is being written) and cleaned to memory after it.
 *
 * Boot-args: battery=1 (asks the loader for the page; nothing happens without it);
 * battery_current_sign=-1 when the firmware's current turns out to count charge as negative
 * (to be checked on the phone with a charger attached); battery_design_mah=N (optional known design capacity).
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/annibale_input.h>
#include <sys/systm.h>
#include <vm/memory_types.h>

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern kern_return_t thread_terminate(thread_t thread);
extern bool AnnibaleSMCStart(void);             /* iokit/Kernel/AnnibaleSMC.cpp */
extern bool AnnibaleBatteryStart(void);         /* iokit/Kernel/AnnibaleBattery.cpp */

#include "annibale_battery_loader_proto.h"

static volatile const struct loader_battery *page;

static bool
read_page(struct loader_battery *copy)
{
	for (int attempt = 0; attempt < 10; attempt++) {
		uint32_t before = page->sequence;

		__asm__ volatile ("dmb ish" ::: "memory");
		if ((before & 1) == 0) {
			memcpy(copy, (const void *)(uintptr_t)page, sizeof(*copy));
			__asm__ volatile ("dmb ish" ::: "memory");
			if (page->sequence == before) {
				return true;
			}
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	return false;
}

static void
battery_loader_thread(__unused void *parameter, __unused wait_result_t result)
{
	struct loader_battery now;
	struct annibale_battery_state state;
	int32_t sign = 1;
	uint32_t design_mah = 0, last_polls = 0, stale = 0, shown = 0;
	bool warned_hot = false, warned_stale = false;

	PE_parse_boot_argn("battery_current_sign", &sign, sizeof(sign));
	PE_parse_boot_argn("battery_design_mah", &design_mah, sizeof(design_mah));
	if (sign != -1) {
		sign = 1;
	}
	for (;;) {
		if (read_page(&now) && battery_loader_convert(&now, sign, design_mah, &state)) {
			if (shown < 3 || (now.flags & LOADER_BATTERY_VALID) == 0) {
				if (shown < 20) {
					shown++;
					printf("battery: %d%%%s, %d mV, %d mA, %d C, charger %s, flags %#x, action %u, %u polls (%u failed)\n",
					    now.soc_percent, (now.flags & LOADER_BATTERY_SOC_ESTIMATED) ? " (from the voltage)" : "",
					    now.voltage_mv, now.current_ma, now.temperature_c,
					    (now.flags & LOADER_BATTERY_CHARGER_PRESENT) ? "attached" : "absent", now.flags,
					    now.charger_action, now.polls, now.failures);
				}
			}
			if (battery_loader_too_hot(&now) && !warned_hot) {
				warned_hot = true;
				printf("battery: WARNING: battery at %d C\n", now.temperature_c);
			} else if (!battery_loader_too_hot(&now)) {
				warned_hot = false;
			}
			/* the loader polls every 5 s; three quiet rounds mean it stopped (the storage list is ours, or it is held) */
			stale = now.polls == last_polls ? stale + 1 : 0;
			last_polls = now.polls;
			if (stale >= 3 && !warned_stale) {
				warned_stale = true;
				printf("battery: the loader has not read the battery for %u s\n", stale * 5);
			} else if (stale == 0) {
				warned_stale = false;
			}
			if (now.flags & LOADER_BATTERY_VALID) {
				annibale_battery_report(&state);
			}
		}
		delay_for_interval(5, NSEC_PER_SEC);
	}
}

void
annibale_battery_loader_init(void)
{
	uint64_t pa = 0;
	uint32_t enabled = 0;
	thread_t thread;
	vm_offset_t base;

	if (!annibale_platform_is_waffle()) {
		return;
	}
	/* as on the K90: batteryintelligenced aborts without an AppleSMC service and a power source */
	if (!AnnibaleSMCStart()) {
		printf("battery: the AppleSMC stub failed to register\n");
	}
	if (!AnnibaleBatteryStart()) {
		printf("battery: the power source service failed to register\n");
	}
	if (!PE_parse_boot_argn("battery", &enabled, sizeof(enabled)) || enabled != 1) {
		return;
	}
	if (!PE_parse_boot_argn("battery_shared_pa", &pa, sizeof(pa)) || pa == 0 || (pa & 7) != 0) {
		printf("battery: the loader gave no battery page (battery_shared_pa=)\n");
		return;
	}
	base = ml_io_map_unmappable((vm_offset_t)(pa & ~0xfffULL), 0x2000, VM_WIMG_WCOMB);
	if (base == 0) {
		printf("battery: cannot map the loader's page at %#llx\n", pa);
		return;
	}
	page = (volatile const struct loader_battery *)(base + (pa & 0xfff));
	if (page->magic != LOADER_BATTERY_MAGIC || page->version != LOADER_BATTERY_VERSION ||
	    page->size != sizeof(struct loader_battery)) {
		printf("battery: the page at %#llx is not the loader's (magic %#llx, version %u, size %u)\n", pa,
		    page->magic, page->version, page->size);
		return;
	}
	printf("battery: reading the loader's battery page at %#llx\n", pa);
	if (kernel_thread_start(battery_loader_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
