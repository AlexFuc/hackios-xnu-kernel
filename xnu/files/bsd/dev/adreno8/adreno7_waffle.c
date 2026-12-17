/*
 * OnePlus 12 (waffle, SM8650) / Adreno 750 ("gen7-9-1", chip id 0x43051401): bring-up probes.
 *
 * The Adreno 830 stepper next door (adreno8.c) is written for SM8750's gen8 GPU; the Adreno 750 is
 * gen7: other register blocks, another GMU firmware (gmu_gen70900.bin), other clock-controller
 * offsets. This file starts its own stepper with the same rules: nothing happens without the
 * boot-arg, every step names the accesses it is about to make before it makes them (the loader
 * keeps the last lines of the log if the phone stops), and a step that finds something unexpected
 * stops the sequence.
 *
 * Addresses come from the phone's own device tree (qcom,kgsl-3d0@3d00000, qcom,gmu@3d69000,
 * clock-controller@3d90000, kgsl-smmu@3da0000, qfprom@221c2000/gpu_speed_bin@9b) and the
 * clock-controller offsets from mainline gpucc-sm8650.c.
 *
 *   1  speed bin (QFPROM), GCC's GPU configuration clock, the GPU's RPMh resources and what the
 *      apps RSC's command slots hold                                               -- reads only
 *   2  the GPU clock controller as the boot loader left it: GDSCs, branches, PLLs,
 *      clock sources                                                                -- reads only
 *   3  the GPU's CX power domain on: gpucc cx_gdscr bit 0 (collapse) cleared, as Linux's gdsc.c does for
 *      gpu_cx_gdsc (VOTABLE | RETAIN_FF_ENABLE), then gds_hw_ctrl bit 31 polled for half a second at most.
 *      The boot loader leaves it off (run 17, 2026-12-17: gdscr 0x22f801, hw ctrl 0x2800010a). When the
 *      sequence ends the saved gdscr goes back, so CX is off again, unless adreno7_keep=1.  -- one write
 *   4  with CX up: its clocks running (cxo, cx_gmu), then the CX side answering: cx_misc (GMU memory
 *      retention, feature fuses) and the RSCC (the GPU's own RSC: asleep or awake, sequencer busy).
 *      Offsets as kgsl's gen7_reg.h and K90's adreno8 step 4; bases from this phone's device tree
 *      (kgsl-3d0 reg-names cx_misc@3d9e000, rscc@3d50000).                               -- reads only
 *   5  with CX up and its clocks running: the GMU itself, where its firmware will go -- the Cortex-M3's
 *      reset and boot configuration, the firmware's busy and result words, the HFI status, the RPMh
 *      power state, the always-on counter (read twice: it counts when the GMU's clocks run), the AO
 *      block's CX busy status and AHB fence, and the first words of its instruction memory (ITCM).
 *      kgsl's gen7_reg.h gives them in words from kgsl-3d0's base (0x3d00000); all lie in this phone's
 *      qcom,gmu@3d69000 "gmu" range 0x3d68000..0x3d9f000.                               -- reads only
 *   6  with the Cortex-M3 confirmed in reset (step 5: sysreset bit 0, fw init result 0): two words written
 *      into the GMU's data memory (DTCM, gen7_reg.h GEN7_GMU_CM3_DTCM_START 0x1c400: 0x3d71000) and read
 *      back, then the two words found there put back -- the way its firmware will go in, as the K90's
 *      adreno8 step 7 does.                                          -- two writes, undone
 *   7  the branches the GMU and the GPU's SMMU need, as the K90's adreno8 step 5 turns them on: gpucc
 *      hlos1_vote_gpu_smmu (0x7000), memnoc_gfx (0x9150), hub_aon (0x93e8), all BRANCH_HALT_VOTED in
 *      gpucc-sm8650.c, bit 0 each; their halt bits are printed, not relied on. GCC's gpu_memnoc_gfx
 *      (0x71010) is left as the boot loader has it (0x80000003: enabled, under hardware gating). What
 *      the branches held is put back when CX is, unless adreno7_keep=1.          -- three writes, undone
 *   8  the GPU's SMMU (kgsl-smmu@3da0000, size 0x40000, qsmmu-v500: the K90's layout and address): its ID
 *      registers, the stream match table and what each entry routes to, the contexts' kinds, and contexts
 *      0..3 (GPU, LPAC, secure, and 2 for the GMU as the K90 takes it; this phone's gmu@3d69000 is stream 5
 *      as the K90's). The GMU's firmware runs from DDR at its address 0x4000 (gmu_gen70900.bin's second
 *      data block, 0x12ff0 bytes), so this SMMU must map it before step 9 can load it. Offsets as
 *      adreno8_private.h (SMMUv2).                                                  -- reads only
 *
 *   adreno7_gcc=1 lets step 1 turn GCC's GPU configuration clock on when it finds it off: the one write
 *      so far, the one Linux's gcc-sm8650.c makes at probe for every boot (qcom_branch_set_clk_en(0x71004),
 *      bit 0 of the branch). The OnePlus 12's boot loader leaves it off (run of 2026-12-17, 0x80000003).
 *
 * adreno7=N        run steps 1..N (only on waffle; N above the steps written so far is capped)
 * adreno7_keep=1   leave CX on at the end (for the steps after 3)
 * adreno7_pause=MS pause before each step's accesses (default 0), so a live log shows where a stop happened
 */

#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/annibale_input.h>
#include <sys/annibale_rpmh.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

void adreno7_init(void);

#define ADRENO7_STEPS           8u

struct adreno7_block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static struct adreno7_block qfprom = { "qfprom", 0x221c2000, 0x2000, 0 };
static struct adreno7_block gcc = { "gcc", 0x00100000, 0x1f4200, 0 };
static struct adreno7_block gpucc = { "gpucc", 0x03d90000, 0xa000, 0 };
static struct adreno7_block cx_misc = { "cx_misc", 0x03d9e000, 0x2000, 0 };
static struct adreno7_block rscc = { "rscc", 0x03d50000, 0x10000, 0 };
static struct adreno7_block gmu = { "gmu", 0x03d68000, 0x37000, 0 };
static struct adreno7_block smmu = { "smmu", 0x03da0000, 0x40000, 0 };
static struct adreno7_block rsc = { "apps rsc drv-2", 0x17a20000, 0x10000, 0 };

static uint32_t adreno7_step;
static uint32_t adreno7_pause_ms;
static uint32_t adreno7_gcc;
static uint32_t adreno7_keep;
static bool adreno7_cx_changed;
static uint32_t adreno7_cx_saved;

#define CBCR_HW_ENABLED         0x3u    /* bit 0 enable, bit 1 hardware control */

/* QFPROM: gpu_speed_bin@9b, bits 4..6 of that byte; SM8450 and later want aligned 32-bit reads. */
#define QFPROM_SPEED_BIN_WORD   0x98u
#define QFPROM_SPEED_BIN_SHIFT  (8u * (0x9bu - 0x98u) + 4u)
#define QFPROM_SPEED_BIN_MASK   0x7u

/* GCC: gcc_gpu_cfg_ahb_clk, the clock the GPU's own registers (and the clock controller's) answer on;
 * gcc-sm8650.c keeps it always on. Bit 31 of a branch register: the clock is off. */
#define GCC_GPU_CFG_AHB_CBCR    0x71004u
#define GCC_GPU_MEMNOC_GFX_CBCR 0x71010u
#define GCC_GPU_SNOC_DVM_GFX_CBCR 0x71018u
#define CBCR_OFF                (1u << 31)

/* GPU clock controller (gpucc-sm8650.c) */
#define GPUCC_PLL0              0x0000u
#define GPUCC_PLL1              0x1000u
#define GPUCC_GX_GDSCR          0x905cu
#define GPUCC_GX_GFX3D_CBCR     0x90a8u
#define GPUCC_GX_VSENSE_CBCR    0x90b0u
#define GPUCC_GX_GMU_CBCR       0x90bcu
#define GPUCC_GX_FF_CBCR        0x90c0u
#define GPUCC_CX_GDSCR          0x9108u
#define GPUCC_AHB_CBCR          0x911cu
#define GPUCC_SLEEP_CBCR        0x9134u
#define GPUCC_CX_GMU_CBCR       0x913cu
#define GPUCC_CXO_CBCR          0x9144u
#define GPUCC_HUB_CX_INT_CBCR   0x9148u
#define GPUCC_CX_FF_CBCR        0x914cu
#define GPUCC_MEMNOC_GFX_CBCR   0x9150u
#define GPUCC_CX_HW_CTRL        0x9168u
#define GPUCC_GMU_RCG           0x9318u
#define GPUCC_HUB_AON_CBCR      0x93e8u
#define GPUCC_HUB_RCG           0x93ecu
#define GPUCC_FF_RCG            0x9474u
#define GPUCC_SMMU_VOTE_CBCR    0x7000u
#define GDSC_POWER_ON           (1u << 31)      /* GDSCR bit 31: PWR_ON */
#define CX_MISC_TCM_RET         0x00e4u         /* 1: the GMU's memories were kept (a warm start) */
#define CX_MISC_SW_FUSE         0x1000u         /* feature fuse bits */
#define RSCC_RSC_STATUS         (4u * 0x4u)     /* bit 16: the RSC is asleep */
#define RSCC_DRV_CTRL           (4u * 0xcu)
#define RSCC_SEQ_BUSY           (4u * 0x101u)
#define RSCC_ASLEEP             (1u << 16)
/* the GMU (gen7_reg.h, words from 0x3d00000), as byte offsets into the gmu block at 0x3d68000 */
#define GMU_REG(w)              (4u * (w) - 0x68000u)
#define GMU_CM3_ITCM            GMU_REG(0x1b400u)
#define GMU_CM3_DTCM            GMU_REG(0x1c400u)
#define GMU_CM3_SYSRESET        GMU_REG(0x1f800u)       /* 1: the Cortex-M3 held in reset */
#define GMU_CM3_BOOT_CONFIG     GMU_REG(0x1f801u)
#define GMU_CM3_FW_BUSY         GMU_REG(0x1f81au)
#define GMU_CM3_FW_INIT_RESULT  GMU_REG(0x1f81cu)
#define GMU_AO_COUNTER_L        GMU_REG(0x1f888u)
#define GMU_AO_COUNTER_H        GMU_REG(0x1f889u)
#define GMU_RPMH_POWER_STATE    GMU_REG(0x1f8ecu)
#define GMU_HFI_CTRL_STATUS     GMU_REG(0x1f980u)
#define GMU_GENERAL_0           GMU_REG(0x1f9c5u)
#define GMU_AO_CX_BUSY_STATUS   GMU_REG(0x23b0cu)
#define GMU_AO_AHB_FENCE_CTRL   GMU_REG(0x23b10u)
/* the GPU's SMMU (SMMUv2; adreno8_private.h) */
#define SMMU_SCR0               0x000u
#define SMMU_IDR0               0x020u          /* [7:0] stream match registers */
#define SMMU_IDR1               0x024u          /* bit 31 64K pages, [30:28] log2(pages)-1, [7:0] contexts */
#define SMMU_IDR2               0x028u
#define SMMU_IDR7               0x03cu
#define SMMU_SGFSR              0x048u
#define SMMU_SMR(n)             (0x800u + 4u * (n))
#define SMMU_S2CR(n)            (0xc00u + 4u * (n))
#define SMMU_CBAR(n)            (4u * (n))      /* in the second page */
#define SMMU_CB_SCTLR           0x00u
#define SMMU_CB_TTBR0           0x20u
#define SMMU_CB_TCR             0x30u
#define SMMU_CB_FSR             0x58u
#define GDSC_SW_COLLAPSE        (1u << 0)       /* GDSCR bit 0: collapse asked */
#define GDSC_HW_CONTROL         (1u << 1)       /* GDSCR bit 1: under hardware control */

/* apps RSC: command slots ("TCS") from 0xd00, 0x2a0 apart; RSC version 3 register layout */
#define RSC_TCS_BASE            0xd00u
#define RSC_TCS(n)              (RSC_TCS_BASE + 0x2a0u * (n))
#define RSC_TCS_SLOTS           10u

static void
adreno7_sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static bool
adreno7_map(struct adreno7_block *b)
{
	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
	if (b->base == 0) {
		printf("adreno7: %u: cannot map %s at %#x\n", adreno7_step, b->name, b->phys);
	}
	return b->base != 0;
}

/* Named reads: the line goes out first, so that the last line of a stopped phone's log names the access. */
static uint32_t
adreno7_get(struct adreno7_block *b, const char *what, uint32_t offset)
{
	uint32_t value;

	if (!adreno7_map(b)) {
		return UINT32_MAX;
	}
	printf("adreno7: %u: read %s %s (%#x)\n", adreno7_step, b->name, what, b->phys + offset);
	value = *(volatile uint32_t *)(b->base + offset);
	printf("adreno7: %u:   = %#x\n", adreno7_step, value);
	return value;
}

/* Named writes, the same way: the line first, then the write, then a barrier. */
static void
adreno7_put(struct adreno7_block *b, const char *what, uint32_t offset, uint32_t value)
{
	if (!adreno7_map(b)) {
		return;
	}
	printf("adreno7: %u: write %s %s (%#x) = %#x\n", adreno7_step, b->name, what, b->phys + offset, value);
	*(volatile uint32_t *)(b->base + offset) = value;
	__builtin_arm_dsb(0xf);
}

static void
adreno7_rail(const char *name)
{
	uint32_t address = annibale_cmd_db_lookup(name, NULL, NULL);

	if (address != 0) {
		printf("adreno7: %u: RPMh resource %s at %#x\n", adreno7_step, name, address);
	} else {
		printf("adreno7: %u: RPMh resource %s: not in the command database\n", adreno7_step, name);
	}
}

/* ---- step 1 ------------------------------------------------------------------------------------- */

static bool
adreno7_step_outside(void)
{
	uint32_t word, ahb;

	word = adreno7_get(&qfprom, "speed bin word", QFPROM_SPEED_BIN_WORD);
	if (word == UINT32_MAX) {
		return false;
	}
	printf("adreno7: 1: speed bin %u (the stock tables of this phone: qcom,gpu-pwrlevels-0, 11 levels from 905 MHz)\n",
	    (word >> QFPROM_SPEED_BIN_SHIFT) & QFPROM_SPEED_BIN_MASK);

	ahb = adreno7_get(&gcc, "gpu_cfg_ahb", GCC_GPU_CFG_AHB_CBCR);
	adreno7_get(&gcc, "gpu_memnoc_gfx", GCC_GPU_MEMNOC_GFX_CBCR);
	adreno7_get(&gcc, "gpu_snoc_dvm_gfx", GCC_GPU_SNOC_DVM_GFX_CBCR);
	/*
	 * 0x80000003 is enabled (bit 0) under hardware control (bit 1): it reads off while nothing uses it and
	 * runs when something does. gcc_disp_ahb_clk reads the same while the display engine answers (run 14,
	 * 2026-12-17), and MiniFramebufferFlip.inc's flip_branch_on accepts it; so does this step.
	 */
	bool hw_gated = ahb != UINT32_MAX && (ahb & CBCR_HW_ENABLED) == CBCR_HW_ENABLED;

	if (hw_gated) {
		printf("adreno7: 1: gpu_cfg_ahb %#x: enabled under hardware control, as Linux leaves it\n", ahb);
	}
	if (!hw_gated && ahb != UINT32_MAX && (ahb & CBCR_OFF) != 0 && adreno7_gcc) {
		printf("adreno7: 1: write gcc gpu_cfg_ahb (%#x) = %#x: enable, as Linux's gcc-sm8650 probe does\n",
		    gcc.phys + GCC_GPU_CFG_AHB_CBCR, ahb | 1u);
		*(volatile uint32_t *)(gcc.base + GCC_GPU_CFG_AHB_CBCR) = ahb | 1u;
		__builtin_arm_dsb(0xf);
		for (uint32_t i = 0; i < 100 && ((ahb = *(volatile uint32_t *)(gcc.base + GCC_GPU_CFG_AHB_CBCR)) & CBCR_OFF); i++) {
			delay(10);
		}
		printf("adreno7: 1:   gpu_cfg_ahb now %#x (%s)\n", ahb, (ahb & CBCR_OFF) ? "still off" : "on");
	}
	if (!hw_gated && (ahb == UINT32_MAX || (ahb & CBCR_OFF) != 0)) {
		/* step 2 reads the GPU clock controller over this clock: without it a read could stall the bus */
		printf("adreno7: 1: GCC's GPU configuration clock is off (%#x): stopping before the clock controller\n", ahb);
		return false;
	}

	adreno7_rail("gfx.lvl");
	adreno7_rail("cx.lvl");
	adreno7_rail("mx.lvl");
	adreno7_rail("mxc.lvl");
	adreno7_rail("gmxc.lvl");
	adreno7_rail("ebi.lvl");
	adreno7_rail("ldob4");          /* the touch screen's I/O supply: what annibale_syna_tcm.c asks for */

	/* What the firmware left in the apps RSC's slots: slot 0 held a request on the run of 2026-12-17,
	 * so the touch driver's fixed-slot vote never went out. Version 3 layout: wait 0x20, control 0x24,
	 * status 0x28, enable 0x2c, commands from 0x34, 24 bytes apart. */
	uint32_t id = adreno7_get(&rsc, "identity", 0);
	if (id == UINT32_MAX) {
		return false;
	}
	adreno7_get(&rsc, "irq enable", RSC_TCS_BASE + 0x0);
	adreno7_get(&rsc, "irq status", RSC_TCS_BASE + 0x4);
	for (uint32_t n = 0; n < RSC_TCS_SLOTS; n++) {
		uint32_t base = RSC_TCS(n);
		uint32_t control = *(volatile uint32_t *)(rsc.base + base + 0x24);
		uint32_t status = *(volatile uint32_t *)(rsc.base + base + 0x28);
		uint32_t enable = *(volatile uint32_t *)(rsc.base + base + 0x2c);

		printf("adreno7: 1: TCS%u control %#x status %#x enable %#x wait %#x\n", n, control, status, enable,
		    *(volatile uint32_t *)(rsc.base + base + 0x20));
		for (uint32_t c = 0; c < 16 && (enable >> c) != 0; c++) {
			uint32_t at = base + 0x34 + 24 * c;
			if ((enable & (1u << c)) == 0) {
				continue;
			}
			printf("adreno7: 1: TCS%u cmd%u msgid %#x address %#x data %#x\n", n, c,
			    *(volatile uint32_t *)(rsc.base + at), *(volatile uint32_t *)(rsc.base + at + 4),
			    *(volatile uint32_t *)(rsc.base + at + 8));
		}
	}
	return true;
}

/* ---- step 2 ------------------------------------------------------------------------------------- */

static void
adreno7_branch(const char *name, uint32_t offset)
{
	uint32_t v = adreno7_get(&gpucc, name, offset);

	if (v != UINT32_MAX) {
		printf("adreno7: 2: %s is %s%s\n", name, (v & CBCR_OFF) ? "off" : "on", (v & 1u) ? ", enabled by software" : "");
	}
}

static void
adreno7_rcg(const char *name, uint32_t offset)
{
	uint32_t cmd = adreno7_get(&gpucc, name, offset);
	uint32_t cfg = adreno7_get(&gpucc, name, offset + 4);

	if (cmd != UINT32_MAX && cfg != UINT32_MAX) {
		/* CFG: [4:0] divider (2*div-1), [10:8] source, [13:12] mode */
		printf("adreno7: 2: %s source %u, divider %u.%u, %s\n", name, (cfg >> 8) & 7, ((cfg & 0x1f) + 1) / 2,
		    (cfg & 1) ? 5 : 0, (cmd & CBCR_OFF) ? "root off" : "root on");
	}
}

static bool
adreno7_step_gpucc(void)
{
	uint32_t cx = adreno7_get(&gpucc, "cx gdscr", GPUCC_CX_GDSCR);

	if (cx == UINT32_MAX) {
		printf("adreno7: 2: the GPU clock controller does not answer (all ones)\n");
		return false;
	}
	printf("adreno7: 2: GPU CX power domain is %s\n", (cx & GDSC_POWER_ON) ? "on" : "off");
	adreno7_get(&gpucc, "cx hw control", GPUCC_CX_HW_CTRL);
	uint32_t gx = adreno7_get(&gpucc, "gx gdscr", GPUCC_GX_GDSCR);
	if (gx != UINT32_MAX) {
		printf("adreno7: 2: GPU GX power domain is %s\n", (gx & GDSC_POWER_ON) ? "on" : "off");
	}
	adreno7_branch("ahb", GPUCC_AHB_CBCR);
	adreno7_branch("cxo", GPUCC_CXO_CBCR);
	adreno7_branch("sleep", GPUCC_SLEEP_CBCR);
	adreno7_branch("cx_gmu", GPUCC_CX_GMU_CBCR);
	adreno7_branch("gx_gmu", GPUCC_GX_GMU_CBCR);
	adreno7_branch("hub_cx_int", GPUCC_HUB_CX_INT_CBCR);
	adreno7_branch("hub_aon", GPUCC_HUB_AON_CBCR);
	adreno7_branch("cx_ff", GPUCC_CX_FF_CBCR);
	adreno7_branch("gx_ff", GPUCC_GX_FF_CBCR);
	adreno7_branch("memnoc_gfx", GPUCC_MEMNOC_GFX_CBCR);
	adreno7_branch("gx_gfx3d", GPUCC_GX_GFX3D_CBCR);
	adreno7_branch("gx_vsense", GPUCC_GX_VSENSE_CBCR);
	adreno7_branch("hlos1_vote_gpu_smmu", GPUCC_SMMU_VOTE_CBCR);
	adreno7_rcg("gmu_clk_src", GPUCC_GMU_RCG);
	adreno7_rcg("hub_clk_src", GPUCC_HUB_RCG);
	adreno7_rcg("ff_clk_src", GPUCC_FF_RCG);
	for (uint32_t i = 0; i < 8; i++) {
		adreno7_get(&gpucc, "pll0, read only", GPUCC_PLL0 + 4 * i);
	}
	for (uint32_t i = 0; i < 8; i++) {
		adreno7_get(&gpucc, "pll1, read only", GPUCC_PLL1 + 4 * i);
	}
	return true;
}

/* ---- step 3 ------------------------------------------------------------------------------------- */

static bool
adreno7_cx_on(void)
{
	return ((*(volatile uint32_t *)(gpucc.base + GPUCC_CX_GDSCR) |
	       *(volatile uint32_t *)(gpucc.base + GPUCC_CX_HW_CTRL)) & GDSC_POWER_ON) != 0;
}

/* gdsc.c gdsc_check_status(): with gds_hw_ctrl set it is that register's bit 31 that says on or off. */
static uint32_t
adreno7_cx_wait(bool on)
{
	uint32_t us = 0;

	while (adreno7_cx_on() != on && us < 500000) {
		delay(100);
		us += 100;
	}
	return us;
}

static bool
adreno7_step_cx_power(void)
{
	uint32_t gdscr = adreno7_get(&gpucc, "cx gdscr", GPUCC_CX_GDSCR);
	uint32_t hw = adreno7_get(&gpucc, "cx hw control", GPUCC_CX_HW_CTRL);
	uint32_t us;

	if (gdscr == UINT32_MAX || hw == UINT32_MAX) {
		printf("adreno7: 3: the GPU clock controller does not answer (all ones)\n");
		return false;
	}
	if ((gdscr | hw) & GDSC_POWER_ON) {
		printf("adreno7: 3: CX is on already: leaving it as it is\n");
		return true;
	}
	if (gdscr & GDSC_HW_CONTROL) {
		printf("adreno7: 3: CX is off and under hardware control (%#x): not ours to switch\n", gdscr);
		return false;
	}
	if (!(gdscr & GDSC_SW_COLLAPSE)) {
		printf("adreno7: 3: CX is off with no collapse asked (%#x): something else holds it down; stopping\n", gdscr);
		return false;
	}
	adreno7_cx_saved = gdscr;
	adreno7_cx_changed = true;
	adreno7_put(&gpucc, "cx gdscr: collapse off", GPUCC_CX_GDSCR, gdscr & ~GDSC_SW_COLLAPSE);
	us = adreno7_cx_wait(true);
	adreno7_get(&gpucc, "cx gdscr", GPUCC_CX_GDSCR);
	adreno7_get(&gpucc, "cx hw control", GPUCC_CX_HW_CTRL);
	if (!adreno7_cx_on()) {
		printf("adreno7: 3: CX stayed off for %u us after the write\n", us);
		return false;
	}
	printf("adreno7: 3: CX IS ON: %u us after the write\n", us);
	/* what came up with it: the branches that live in CX */
	adreno7_branch("ahb", GPUCC_AHB_CBCR);
	adreno7_branch("cxo", GPUCC_CXO_CBCR);
	adreno7_branch("cx_gmu", GPUCC_CX_GMU_CBCR);
	adreno7_branch("hub_cx_int", GPUCC_HUB_CX_INT_CBCR);
	return true;
}

/* ---- step 4 ------------------------------------------------------------------------------------- */

static bool
adreno7_step_cx_awake(void)
{
	uint32_t cxo, gmu, tcm, status;

	if (!adreno7_map(&gpucc) || !adreno7_cx_on()) {
		printf("adreno7: 4: CX is off: step 3 first\n");
		return false;
	}
	cxo = adreno7_get(&gpucc, "cxo", GPUCC_CXO_CBCR);
	gmu = adreno7_get(&gpucc, "cx_gmu", GPUCC_CX_GMU_CBCR);
	if (!(cxo & 1u) || (cxo & CBCR_OFF) || !(gmu & 1u) || (gmu & CBCR_OFF)) {
		/* the CX registers answer on these clocks: without them a read could stall the bus */
		printf("adreno7: 4: CX's clocks are not both running (cxo %#x, cx_gmu %#x): stopping before CX's registers\n", cxo, gmu);
		return false;
	}
	tcm = adreno7_get(&cx_misc, "tcm retention", CX_MISC_TCM_RET);
	if (tcm == UINT32_MAX) {
		printf("adreno7: 4: cx_misc does not answer (all ones)\n");
		return false;
	}
	printf("adreno7: 4: the GMU's memories were %s: a %s start\n", tcm == 1 ? "kept" : "not kept", tcm == 1 ? "warm" : "cold");
	adreno7_get(&cx_misc, "sw fuse", CX_MISC_SW_FUSE);
	adreno7_get(&rscc, "drv ctrl", RSCC_DRV_CTRL);
	status = adreno7_get(&rscc, "rsc status", RSCC_RSC_STATUS);
	adreno7_get(&rscc, "seq busy drv0", RSCC_SEQ_BUSY);
	if (status == UINT32_MAX) {
		printf("adreno7: 4: the RSCC does not answer (all ones)\n");
		return false;
	}
	printf("adreno7: 4: CX answers; the GPU's RSC is %s\n", (status & RSCC_ASLEEP) ? "asleep (the GMU wakes it first)" : "awake");
	return true;
}

/* ---- step 5 ------------------------------------------------------------------------------------- */

static bool
adreno7_step_gmu(void)
{
	uint32_t cxo, cx_gmu, reset, lo1, lo2;

	if (!adreno7_map(&gpucc) || !adreno7_cx_on() || !adreno7_map(&gmu)) {
		printf("adreno7: 5: CX is off or the GMU cannot be mapped: steps 3 and 4 first\n");
		return false;
	}
	cxo = *(volatile uint32_t *)(gpucc.base + GPUCC_CXO_CBCR);
	cx_gmu = *(volatile uint32_t *)(gpucc.base + GPUCC_CX_GMU_CBCR);
	if ((cxo & CBCR_OFF) || (cx_gmu & CBCR_OFF)) {
		printf("adreno7: 5: CX's clocks are not both running (cxo %#x, cx_gmu %#x): stopping before the GMU\n", cxo, cx_gmu);
		return false;
	}
	reset = adreno7_get(&gmu, "cm3 sysreset", GMU_CM3_SYSRESET);
	if (reset == UINT32_MAX) {
		printf("adreno7: 5: the GMU does not answer (all ones)\n");
		return false;
	}
	adreno7_get(&gmu, "cm3 boot config", GMU_CM3_BOOT_CONFIG);
	adreno7_get(&gmu, "cm3 fw busy", GMU_CM3_FW_BUSY);
	adreno7_get(&gmu, "cm3 fw init result", GMU_CM3_FW_INIT_RESULT);
	adreno7_get(&gmu, "hfi ctrl status", GMU_HFI_CTRL_STATUS);
	adreno7_get(&gmu, "rpmh power state", GMU_RPMH_POWER_STATE);
	adreno7_get(&gmu, "general 0", GMU_GENERAL_0);
	adreno7_get(&gmu, "ao cx busy status", GMU_AO_CX_BUSY_STATUS);
	adreno7_get(&gmu, "ao ahb fence ctrl", GMU_AO_AHB_FENCE_CTRL);
	lo1 = adreno7_get(&gmu, "always-on counter low", GMU_AO_COUNTER_L);
	adreno7_sleep_ms(1);
	lo2 = adreno7_get(&gmu, "always-on counter low, 1 ms later", GMU_AO_COUNTER_L);
	adreno7_get(&gmu, "always-on counter high", GMU_AO_COUNTER_H);
	adreno7_get(&gmu, "itcm word 0", GMU_CM3_ITCM);
	adreno7_get(&gmu, "itcm word 1", GMU_CM3_ITCM + 4u);
	printf("adreno7: 5: the GMU answers; its processor is %s; the always-on counter %s (+%u in 1 ms, 19.2 MHz: about 19200)\n",
	    (reset & 1u) ? "held in reset (no firmware yet)" : "out of reset", lo2 != lo1 ? "counts" : "stands still", lo2 - lo1);
	return true;
}

/* ---- step 6 ------------------------------------------------------------------------------------- */

static bool
adreno7_step_dtcm(void)
{
	static const uint32_t first = 0xfeedfeee, second = 0xace5ba11;
	uint32_t save[2], back[2];

	if (!adreno7_map(&gpucc) || !adreno7_cx_on() || !adreno7_map(&gmu)) {
		printf("adreno7: 6: CX is off or the GMU cannot be mapped: steps 3 to 5 first\n");
		return false;
	}
	if (!(adreno7_get(&gmu, "cm3 sysreset", GMU_CM3_SYSRESET) & 1u) ||
	    adreno7_get(&gmu, "cm3 fw init result", GMU_CM3_FW_INIT_RESULT) != 0) {
		printf("adreno7: 6: the GMU's processor is not confirmed in reset without firmware: its memory is not ours\n");
		return false;
	}
	save[0] = adreno7_get(&gmu, "dtcm word 0", GMU_CM3_DTCM);
	save[1] = adreno7_get(&gmu, "dtcm word 1", GMU_CM3_DTCM + 4u);
	adreno7_put(&gmu, "dtcm word 0: test pattern", GMU_CM3_DTCM, first);
	adreno7_put(&gmu, "dtcm word 1: test pattern", GMU_CM3_DTCM + 4u, second);
	back[0] = adreno7_get(&gmu, "dtcm word 0 back", GMU_CM3_DTCM);
	back[1] = adreno7_get(&gmu, "dtcm word 1 back", GMU_CM3_DTCM + 4u);
	adreno7_put(&gmu, "dtcm word 0: as found", GMU_CM3_DTCM, save[0]);
	adreno7_put(&gmu, "dtcm word 1: as found", GMU_CM3_DTCM + 4u, save[1]);
	if (back[0] != first || back[1] != second) {
		printf("adreno7: 6: the GMU's data memory read back %#x %#x, not what was written; the words found are back\n",
		    back[0], back[1]);
		return false;
	}
	printf("adreno7: 6: the GMU's data memory takes writes (%#x %#x read back); the words found are back\n", back[0], back[1]);
	return true;
}

/* ---- step 7 ------------------------------------------------------------------------------------- */

static const struct {
	const char *name;
	uint32_t cbcr;
} adreno7_branches[] = {
	{ "hlos1_vote_gpu_smmu", GPUCC_SMMU_VOTE_CBCR },
	{ "memnoc_gfx", GPUCC_MEMNOC_GFX_CBCR },
	{ "hub_aon", GPUCC_HUB_AON_CBCR },
};
#define ADRENO7_BRANCHES (sizeof(adreno7_branches) / sizeof(adreno7_branches[0]))
static uint32_t adreno7_branch_saved[ADRENO7_BRANCHES];
static bool adreno7_branches_changed;

static bool
adreno7_step_branches(void)
{
	if (!adreno7_map(&gpucc) || !adreno7_cx_on()) {
		printf("adreno7: 7: CX is off: step 3 first\n");
		return false;
	}
	for (unsigned i = 0; i < ADRENO7_BRANCHES; i++) {
		adreno7_branch_saved[i] = adreno7_get(&gpucc, adreno7_branches[i].name, adreno7_branches[i].cbcr);
	}
	adreno7_branches_changed = true;
	for (unsigned i = 0; i < ADRENO7_BRANCHES; i++) {
		uint32_t value = adreno7_branch_saved[i];
		unsigned waited = 0;

		if (value & 1u) {
			continue;
		}
		adreno7_put(&gpucc, adreno7_branches[i].name, adreno7_branches[i].cbcr, value | 1u);
		while (waited < 100 && (*(volatile uint32_t *)(gpucc.base + adreno7_branches[i].cbcr) & CBCR_OFF)) {
			delay_for_interval(10, NSEC_PER_USEC);
			waited++;
		}
		value = adreno7_get(&gpucc, adreno7_branches[i].name, adreno7_branches[i].cbcr);
		printf("adreno7: 7: %s %s%s\n", adreno7_branches[i].name, (value & CBCR_OFF) ? "still reads off" : "runs",
		    (value & CBCR_OFF) ? " (a voted branch: its halt bit is not one to rely on)" : "");
	}
	return true;
}

static void
adreno7_branches_restore(void)
{
	if (!adreno7_branches_changed || adreno7_keep) {
		return;
	}
	for (unsigned i = 0; i < ADRENO7_BRANCHES; i++) {
		adreno7_put(&gpucc, adreno7_branches[i].name, adreno7_branches[i].cbcr, adreno7_branch_saved[i]);
	}
	adreno7_branches_changed = false;
}

/* ---- step 8 ------------------------------------------------------------------------------------- */

static bool
adreno7_step_smmu(void)
{
	uint32_t idr0, idr1, page, pages, contexts, matches;

	if (!adreno7_map(&gpucc) || !adreno7_cx_on() || !adreno7_map(&smmu)) {
		printf("adreno7: 8: CX is off or the SMMU cannot be mapped: step 3 first\n");
		return false;
	}
	{
		/* the SMMU answers on the GPU's bus clocks and its own vote (kgsl-smmu's clocks): a read without them can stall */
		uint32_t memnoc = adreno7_map(&gcc) ? *(volatile uint32_t *)(gcc.base + GCC_GPU_MEMNOC_GFX_CBCR) : CBCR_OFF;
		uint32_t dvm = adreno7_map(&gcc) ? *(volatile uint32_t *)(gcc.base + GCC_GPU_SNOC_DVM_GFX_CBCR) : CBCR_OFF;
		uint32_t vote = *(volatile uint32_t *)(gpucc.base + GPUCC_SMMU_VOTE_CBCR);

		printf("adreno7: 8: clocks: gcc gpu_memnoc_gfx %#x, gcc gpu_snoc_dvm_gfx %#x, gpucc smmu vote %#x\n", memnoc, dvm, vote);
		/* gcc's branches are hardware-gated or voted (0x80000003, 0x80000001 at boot): enabled is what counts */
		if (!(memnoc & 1u) || !(dvm & 1u) || !(vote & 1u)) {
			printf("adreno7: 8: a clock the SMMU answers on is not enabled (step 7 turns the vote on): stopping before the SMMU\n");
			return false;
		}
	}
	idr0 = adreno7_get(&smmu, "idr0", SMMU_IDR0);
	idr1 = adreno7_get(&smmu, "idr1", SMMU_IDR1);
	if (idr0 == UINT32_MAX || idr1 == UINT32_MAX || idr1 == 0) {
		printf("adreno8: 7: the SMMU does not answer\n");
		return false;
	}
	page = (idr1 >> 31) ? 0x10000u : 0x1000u;
	pages = 2u << ((idr1 >> 28) & 7u);
	contexts = idr1 & 0xffu;
	matches = idr0 & 0xffu;
	printf("adreno8: 7: SMMU: %u stream match registers, %u contexts, %u pages of %#x before the contexts' own (%#x in all; "
	    "the device tree says %#x)\n", matches, contexts, pages, page, 2u * pages * page, smmu.size);
	adreno7_get(&smmu, "idr2", SMMU_IDR2);
	adreno7_get(&smmu, "idr7", SMMU_IDR7);
	adreno7_get(&smmu, "scr0", SMMU_SCR0);
	adreno7_get(&smmu, "sgfsr", SMMU_SGFSR);
	for (uint32_t i = 0; i < matches && i < 16u; i++) {
		adreno7_get(&smmu, "smr", SMMU_SMR(i));
		adreno7_get(&smmu, "s2cr", SMMU_S2CR(i));
	}
	if (page + 4u * 16u > smmu.size) {
		return false;
	}
	for (uint32_t i = 0; i < contexts && i < 16u; i++) {
		adreno7_get(&smmu, "cbar", page + SMMU_CBAR(i));
	}
	for (uint32_t cb = 0; cb < 4u && cb < contexts; cb++) {
		uint32_t base = (pages + cb) * page;

		if (base + page > smmu.size) {
			printf("adreno8: 7: context %u lies past the mapped SMMU: not read\n", cb);
			break;
		}
		adreno7_get(&smmu, "cb sctlr", base + SMMU_CB_SCTLR);
		adreno7_get(&smmu, "cb ttbr0 low", base + SMMU_CB_TTBR0);
		adreno7_get(&smmu, "cb ttbr0 high", base + SMMU_CB_TTBR0 + 4u);
		adreno7_get(&smmu, "cb tcr", base + SMMU_CB_TCR);
		adreno7_get(&smmu, "cb fsr", base + SMMU_CB_FSR);
	}
	printf("adreno8: 7: the SMMU's layout read\n");
	return true;
}

/* At the end of the sequence: CX back as it was found, unless adreno7_keep=1. */
static void
adreno7_cx_restore(void)
{
	uint32_t us;

	if (!adreno7_cx_changed || adreno7_keep) {
		if (adreno7_cx_changed) {
			printf("adreno7: adreno7_keep=1: CX stays on\n");
		}
		return;
	}
	adreno7_branches_restore();
	adreno7_put(&gpucc, "cx gdscr: saved value back", GPUCC_CX_GDSCR, adreno7_cx_saved);
	adreno7_cx_changed = false;
	us = adreno7_cx_wait(false);
	printf("adreno7: CX %s %u us after putting the saved value back (gdscr %#x, hw control %#x)\n",
	    adreno7_cx_on() ? "still on" : "off again", us, *(volatile uint32_t *)(gpucc.base + GPUCC_CX_GDSCR),
	    *(volatile uint32_t *)(gpucc.base + GPUCC_CX_HW_CTRL));
}

void
adreno7_init(void)
{
	static bool (*const each[ADRENO7_STEPS])(void) = { adreno7_step_outside, adreno7_step_gpucc, adreno7_step_cx_power, adreno7_step_cx_awake,
	    adreno7_step_gmu, adreno7_step_dtcm, adreno7_step_branches, adreno7_step_smmu };
	uint32_t asked = 0;

	if (!annibale_platform_is_waffle() || !PE_parse_boot_argn("adreno7", &asked, sizeof(asked)) || asked == 0) {
		return;
	}
	PE_parse_boot_argn("adreno7_pause", &adreno7_pause_ms, sizeof(adreno7_pause_ms));
	PE_parse_boot_argn("adreno7_gcc", &adreno7_gcc, sizeof(adreno7_gcc));
	PE_parse_boot_argn("adreno7_keep", &adreno7_keep, sizeof(adreno7_keep));
	if (asked > ADRENO7_STEPS) {
		printf("adreno7: adreno7=%u: only steps 1..%u exist so far\n", asked, ADRENO7_STEPS);
		asked = ADRENO7_STEPS;
	}
	printf("adreno7: Adreno 750 (OnePlus 12): steps 1..%u, %s%s\n", asked,
	    adreno7_gcc ? "reads, and GCC's GPU configuration clock on if off" : "reads only",
	    asked >= 3 ? "; step 3 switches CX on" : "");
	for (adreno7_step = 1; adreno7_step <= asked; adreno7_step++) {
		if (adreno7_pause_ms != 0) {
			adreno7_sleep_ms(adreno7_pause_ms);
		}
		if (!each[adreno7_step - 1]()) {
			printf("adreno7: step %u stopped the sequence\n", adreno7_step);
			adreno7_cx_restore();
			return;
		}
		printf("adreno7: step %u done\n", adreno7_step);
	}
	adreno7_cx_restore();
}
