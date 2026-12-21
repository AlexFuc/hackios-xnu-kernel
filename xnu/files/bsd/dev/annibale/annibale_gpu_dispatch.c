/* AnnibaleGPU C ABI backed by the SM8750 Adreno 830 driver. */
#include "../adreno8/adreno8_private.h"
#include "../adreno8/adreno8_memory_private.h"
#include "../adreno8/adreno8_secure_private.h"
#include "../adreno8/adreno8_smmu_private.h"
#include "../adreno8/adreno8_bo_private.h"
#include "../adreno8/adreno8_context_private.h"
#include "../adreno8/adreno8_hwsched_private.h"
#include "../adreno8/adreno8_gpu_private.h"
#include "../adreno8/adreno8_zap_private.h"
#include <sys/annibale_input.h>
#ifdef KERNEL
#include <sys/proc.h>
#endif

extern bool AnnibaleGPUStart(void);
extern bool annibale_platform_is_waffle(void);

/* The Adreno 830 of SM8750 (annibale) or the OnePlus 12's Adreno 750 (waffle, adreno8_gen7). */
static inline bool
gpu_platform(void)
{
	return annibale_platform_is_annibale() || annibale_platform_is_waffle();
}

uint32_t gpu_va;
uint32_t gpu_log;

bool
adreno8_step_service(void)
{
	if (!gpu_platform() || !adreno8_gpu8_keep || adreno8_gpu8_return) {
		adreno8_say("adreno8: AnnibaleGPU requires the annibale or waffle platform, keep=1 and return=0\n");
		return false;
	}
	if (!adreno8_bo_enable()) {
		adreno8_say("adreno8: AnnibaleGPU external BO enable was refused\n");
		return false;
	}
	adreno8_hfi_irq_attach();
	gpu_va = 0; /* The shared address space has no per-client placement or BO-count query. */
	PE_parse_boot_argn("gpu_log", &gpu_log, sizeof(gpu_log));
	if (!AnnibaleGPUStart()) {
		adreno8_say("adreno8: AnnibaleGPU service registration failed\n");
		adreno8_bo_stop();
		return false;
	}
	adreno8_memory_set_recover_armed(adreno8_gpu_recover_enabled);
	if (adreno8_gpu8_ifpc) {
		adreno8_gpu_oob_release();
	}
	adreno8_say(adreno8_gen7 ? "adreno8: AnnibaleGPU registered with A750 BOs and standard HWSCHED submission\n" :
	    "adreno8: AnnibaleGPU registered with A830 BOs and standard HWSCHED submission\n");
	return true;
}

bool
annibale_gpu_ready(void)
{
	return gpu_platform() && adreno8_bo_ready();
}

/* Without the health check annibale_gpu_ready() runs: safe to ask with no lock held. */
bool
annibale_gpu_accepting(void)
{
	return gpu_platform() && adreno8_bo_enabled();
}

bool
annibale_gpu_parameter(uint32_t which, uint64_t *value)
{
	if (!gpu_platform() || !value || !adreno8_bo_ready()) {
		return false;
	}
	switch (which) {
	/* waffle: gen7_9_1 (adreno-gpulist.h): chip id 0x43051401 from the live DT, 3 MiB GMEM at
	 * ALIGN(3 MiB, 16 MiB) as adreno8_gpu.c's gen7 start programs it, highest bank bit 16. */
	case 0x01: *value = A8G7(830, 750); break;      /* GPU_ID */
	case 0x02: *value = A8G7(0xc00000, annibale_platform_is_waffle() ? adreno8_gpu7_gmem : 0x300000); break; /* GMEM_SIZE: vendor gen8_0_1 / gen7_9_1; gpu_gmem= on the A750 */
	case 0x03: *value = A8G7(0x44050001, 0x43051401); break; /* CHIP_ID: running Android DT */
	case 0x04: *value = adreno8_gx_hz[adreno8_gx_count - 1]; break; /* MAX_FREQ: the fastest speed of the table */
	case 0x06: *value = A8G7(0x04000000, 0x01000000); break; /* GMEM_BASE: GPU setup */
	case 0x07: *value = adreno8_gpu8_preempt ? 2 : 1; break; /* PRIORITIES: RB0 and RB1 */
	case 0x08:                                      /* PP_PGTABLE */
	case 0x09:                                      /* FAULTS: unhealthy state is rejected above */
	case 0x0a:                                      /* SUSPENDS: no suspend transition */
	case 0x11: *value = 0; break;                   /* RAYTRACING: unavailable */
	case 0x10: *value = annibale_platform_is_waffle() ? adreno8_gpu7_hbb : 16; break; /* HIGHEST_BANK_BIT: vendor gen8_0_1; gpu_hbb= on the A750 */
	/* UBWC_SWIZZLE (levels 2 and 3) and MACROTILE_MODE (8 channels): what Mesa's A7xx entries assume
	 * and adreno8_gpu.c's gen7 start programs; said only there, the K90's answers stay as they were */
	case 0x12: if (!annibale_platform_is_waffle()) return false; *value = 0x6; break;
	case 0x13: if (!annibale_platform_is_waffle()) return false; *value = 1; break;
	case 0x14: *value = 0x1fffffffff000ULL; break;  /* UCHE_TRAP_BASE: GPU setup */
	default: return false;
	}
	return true;
}

uint64_t
annibale_gpu_address(uint64_t size, uint32_t *refusal)
{
	if (!gpu_platform()) {
		*refusal = ADRENO8_BO_REFUSE_NOT_READY;
		return 0;
	}
	return adreno8_bo_reserve(size, refusal);
}

void
annibale_gpu_address_free(uint64_t address, uint64_t size)
{
	if (gpu_platform()) {
		(void)adreno8_bo_release(address, size);
	}
}

void
annibale_gpu_space(uint64_t *used, uint32_t *live, uint64_t *largest, unsigned *holes,
    unsigned *most, uint64_t *lost, uint32_t *refused)
{
	*used = *largest = *lost = 0;
	*live = *holes = *most = *refused = 0;
}

bool
annibale_gpu_map(uint64_t address, uint64_t phys, bool read_only)
{
	return gpu_platform() && adreno8_bo_map(address, phys, read_only);
}

bool
annibale_gpu_mapped(void)
{
	return gpu_platform() && adreno8_bo_commit();
}

bool
annibale_gpu_unmap(uint64_t address, uint64_t size)
{
	return gpu_platform() && adreno8_bo_unmap(address, size);
}

void
annibale_gpu_to_memory(void *start, uint64_t size)
{
	if (gpu_platform()) {
		adreno8_to_memory((vm_offset_t)start, size);
	}
}

static bool
annibale_gpu_caller_is_compositor(void)
{
	char who[24] = "";

	proc_selfname(who, sizeof(who));
	return strcmp(who, "backboardd") == 0;
}

static uint32_t
annibale_gpu_caller_slot(void)
{
	if (!adreno8_gpu8_preempt) {
		return ADRENO8_CONTEXT_SLOT_HIGH;
	}
	return annibale_gpu_caller_is_compositor() ?
	    ADRENO8_CONTEXT_SLOT_HIGH : ADRENO8_CONTEXT_SLOT_NORMAL;
}

int32_t
annibale_gpu_context_acquire(uint32_t prio)
{
	if (!gpu_platform() || !adreno8_bo_ready()) {
		return -1;
	}
	if (!adreno8_gpu8_preempt) {
		return (int32_t)ADRENO8_CONTEXT_SLOT_HIGH;
	}
	return adreno8_context_acquire(prio, annibale_gpu_caller_is_compositor(), proc_selfpid());
}

void
annibale_gpu_context_release(int32_t slot)
{
	if (slot < 0 || !gpu_platform()) {
		return;
	}
	adreno8_context_release((uint32_t)slot);
}

bool
annibale_gpu_context_healthy(int32_t slot)
{
	if (!gpu_platform() || !adreno8_bo_ready()) {
		return false;
	}
	if (slot < 0) {
		return true;
	}
	return adreno8_context_healthy((uint32_t)slot);
}

uint32_t
annibale_gpu_context_faults(int32_t slot)
{
	if (slot < 0 || !gpu_platform()) {
		return 0u;
	}
	return adreno8_context_faults((uint32_t)slot);
}

uint32_t
annibale_gpu_submit_slot(int32_t slot, const uint64_t *addresses, const uint32_t *words, uint32_t count)
{
	if (!gpu_platform() || !adreno8_bo_ready()) {
		return 0;
	}
	adreno8_speed_tick();
	if (!adreno8_gpu8_preempt) {
		return adreno8_context_submit(addresses, words, count);
	}
	uint32_t resolved = slot >= 0 ? (uint32_t)slot : annibale_gpu_caller_slot();
	return adreno8_context_submit_slot(resolved, addresses, words, count);
}

uint32_t
annibale_gpu_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count)
{
	return annibale_gpu_submit_slot(-1, addresses, words, count);
}

bool
annibale_gpu_done(uint32_t fence)
{
	return gpu_platform() && adreno8_bo_ready() && adreno8_context_done(fence);
}

uint32_t
annibale_gpu_irqs(void)
{
	return gpu_platform() ? adreno8_hfi_irq_count() : 0;
}

void
annibale_gpu_pause(uint32_t seen, uint32_t poll_us, uint32_t longest_us)
{
	if (gpu_platform()) {
		adreno8_hfi_irq_pause(seen, poll_us, longest_us);
	} else {
		delay_for_interval(poll_us, NSEC_PER_USEC);
	}
}

uint32_t
annibale_gpu_retired(void)
{
	return gpu_platform() ? adreno8_context_retired() : 0;
}

uint32_t
annibale_gpu_retired_for(uint32_t fence)
{
	return gpu_platform() ? adreno8_context_retired_for(fence) : 0;
}

bool
annibale_gpu_progress(uint64_t *sig)
{
	return gpu_platform() && sig != NULL && adreno8_gpu_cp_progress(sig);
}

uint32_t
annibale_gpu_last_for(int32_t slot)
{
	if (!gpu_platform()) {
		return 0;
	}
	if (!adreno8_gpu8_preempt) {
		return adreno8_context_last();
	}
	uint32_t resolved = slot >= 0 ? (uint32_t)slot : annibale_gpu_caller_slot();
	return adreno8_context_last_slot(resolved);
}

uint32_t
annibale_gpu_last(void)
{
	return annibale_gpu_last_for(-1);
}

uint32_t
annibale_gpu_depth_target(int32_t slot, uint32_t depth)
{
	if (!gpu_platform() || !depth) {
		return 0;
	}
	if (!adreno8_gpu8_preempt) {
		uint32_t last = adreno8_context_last();
		return last >= depth ? last - depth + 1u : 0u;
	}
	uint32_t resolved = slot >= 0 ? (uint32_t)slot : annibale_gpu_caller_slot();
	return adreno8_context_depth_target(resolved, depth);
}

void
annibale_gpu_speed(uint32_t *mhz, uint32_t *changes)
{
	*mhz = *changes = 0;
	if (gpu_platform()) {
		adreno8_speed_state(mhz, changes);
	}
}

void
annibale_gpu_speed_idle(void)
{
	if (gpu_platform() && adreno8_bo_ready()) {
		adreno8_speed_idle_tick();
	}
}

void
annibale_gpu_worked(uint64_t *microseconds, uint32_t *submissions, uint32_t by[7])
{
	if (!gpu_platform()) {
		*microseconds = 0;
		*submissions = 0;
		for (unsigned i = 0; i < 7; i++) {
			by[i] = 0;
		}
		return;
	}
	adreno8_hfi_worked(microseconds, submissions, by);
}

void
annibale_gpu_report(const char *why)
{
	if (!gpu_platform()) {
		return;
	}
	adreno8_say("adreno8: AnnibaleGPU %s; last timestamp %u, retired %u; SMMU fault %u\n",
	    why, adreno8_context_last(), adreno8_context_retired(), adreno8_gpu_faulted());
	for (unsigned i = 0; i < 30 && adreno8_hfi_poll(); i++) {
		adreno8_sleep_us(100000);
	}
	adreno8_gpu_hang_dump();
}

#define GPU_RECOVER_MAX         8u
static bool gpu_recover_busy, gpu_recover_terminal;
static uint32_t gpu_recover_count;

bool
annibale_gpu_can_recover(void)
{
	return gpu_platform() && adreno8_gpu_recover_enabled && !gpu_recover_terminal &&
	    gpu_recover_count < GPU_RECOVER_MAX;
}

static bool
annibale_gpu_recover_abort(bool *terminal)
{
	*terminal = true;
	adreno8_memory_set_recover_armed(false);
	adreno8_bo_stop();
	return false;
}

bool
annibale_gpu_recover(void)
{
	if (!gpu_platform()) {
		return false;
	}
	if (!adreno8_gpu_recover_enabled || gpu_recover_busy || gpu_recover_terminal ||
	    gpu_recover_count >= GPU_RECOVER_MAX) {
		return annibale_gpu_recover_abort(&gpu_recover_terminal);
	}
	gpu_recover_busy = true;
	if (!adreno8_cx_ready() || adreno8_secure_lost() || !adreno8_zap_ready() ||
	    (adreno8_secure_space.is_on && adreno8_space_faulted(&adreno8_secure_space)) ||
	    (adreno8_gmu_space.is_on && adreno8_space_faulted(&adreno8_gmu_space)) ||
	    (adreno8_gpu_space.is_on &&
	    (!adreno8_space_clear_fault(&adreno8_gpu_space) || !adreno8_space_sync(&adreno8_gpu_space))) ||
	    !adreno8_memory_reset_for_recovery()) {
		gpu_recover_busy = false;
		return annibale_gpu_recover_abort(&gpu_recover_terminal);
	}
	adreno8_hfi_reset_for_recovery();
	adreno8_hwsched_reset_for_recovery();
	adreno8_gpu_reset_for_recovery();
	adreno8_context_reset_for_recovery();
	adreno8_gmu_reset_for_recovery();
	if (!adreno8_step_firmware() || !adreno8_step_gmu_start() || !adreno8_step_queues() ||
	    !adreno8_step_tables() || !adreno8_hwsched_start() || !adreno8_step_gx_power() ||
	    !adreno8_gpu_memory_verify() || !adreno8_gpu_cp_init() ||
	    !adreno8_gpu_secure_exit() || !adreno8_gpu_scratch_test() ||
	    !adreno8_context_rebind_for_recovery() || !adreno8_bo_reset_for_recovery()) {
		gpu_recover_busy = false;
		return annibale_gpu_recover_abort(&gpu_recover_terminal);
	}
	adreno8_hfi_irq_resume();
	gpu_recover_count++;
	gpu_recover_busy = false;
	adreno8_say("adreno8: GPU recovery %u/%u completed; submissions resumed\n",
	    gpu_recover_count, GPU_RECOVER_MAX);
	return true;
}

void
annibale_gpu_stop(void)
{
	if (!gpu_platform()) {
		return;
	}
	if (adreno8_bo_ready()) {
		(void)adreno8_context_close();
	}
	adreno8_bo_stop();
}
