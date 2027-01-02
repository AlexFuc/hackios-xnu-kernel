#ifndef _ANNIBALE_WAFFLE_IPA_INC_
#define _ANNIBALE_WAFFLE_IPA_INC_

#include "annibale_waffle_lowdma.h"

/*
 * OnePlus 12 (waffle, SM8650 / pineapple) IPA v5.5 / GSI v5.5 platform adaptation,
 * staged boot-arg gating (waffle_ipa=0/1/2), read-only hardware/firmware probe, and
 * dynamic CMD_DB RPMh SVS2 interconnect + IP0 clock voting.
 *
 * Silicon-verified hardware truth (live-dts.txt, dmesg-coloros.txt, stock ipam.ko / gsim.ko):
 *   - qcom,ipa@3e00000: qcom,ipa-hw-ver = 0x18 (IPA_HW_v5_5), GSI_VER_5_5, EE 0, MSM (1)
 *   - ipa-base = 0x03e00000 (len 0x84000), ipa-cfg-offset = 0x140000 -> active regs 0x03f40000
 *   - gsi-base = 0x03e04000 (len 0xfc000); IRQs: ipa-irq SPI 0x28e (654), gsi-irq SPI 0x1b0 (432)
 *   - Reserved memory: ipa_fw_region 0x9b080000/0x10000, ipa_gsi_region 0x9b090000/0xa000
 *   - Firmware: ipa_fws.mdt (+ .b01..b04), PAS ID 15 (0xf) -> ipa_gsi_region
 *   - Apps SMMU (0x15000000): AP SID 0x4a0, WLAN SID 0x4a1, uC SID 0x4a2, 11ad SID 0x4a4
 *   - Clocks: RPMH_IPA_CLK ("IP0") only (zero GCC IPA clocks on SM8650)
 *   - Divergences from K90 (SM8750):
 *       * Q6 FNR stats count = 52 (end 179, size 0x340) vs 68 (end 195, size 0x440)
 *       * STATS_DROP_OFST = 0x3870, MODEM_MEM_OFST = 0x3898, PDN_CONFIG = 0x4ee8/0x100, END = 0x4fe8
 *       * qcom,ipa-q6-smem-size = 0xb000 (44 KiB) vs 0xd800 (54 KiB)
 *       * RPMh CMD_DB ACV VCD = 12 (vs 13 on SM8750); dynamic CMD_DB BCM voting via CLIENT_MODEM
 */

#define WAFFLE_IPA_WRAPPER_PHYS         0x03e00000ULL
#define WAFFLE_IPA_CFG_OFFSET           0x00140000ULL
#define WAFFLE_IPA_REG_PHYS             (WAFFLE_IPA_WRAPPER_PHYS + WAFFLE_IPA_CFG_OFFSET)
#define WAFFLE_IPA_REG_SIZE             0x00084000ULL
#define WAFFLE_IPA_GSI_PHYS             0x03e04000ULL
#define WAFFLE_IPA_GSI_SIZE             0x000fc000ULL
#define WAFFLE_IPA_FW_REGION_PHYS       0x9b080000ULL
#define WAFFLE_IPA_FW_REGION_SIZE       0x00010000ULL
#define WAFFLE_IPA_GSI_REGION_PHYS      0x9b090000ULL
#define WAFFLE_IPA_GSI_REGION_SIZE      0x0000a000ULL
#define WAFFLE_IPA_PAS_ID               15u
#define WAFFLE_IPA_IRQ_SPI              0x28eu
#define WAFFLE_GSI_IRQ_SPI              0x1b0u
#define WAFFLE_GSI_IRQ_INTID            (32u + WAFFLE_GSI_IRQ_SPI)

#define WAFFLE_IPA_IRQ_DISARMED         0u
#define WAFFLE_IPA_IRQ_ARMED            1u
#define WAFFLE_IPA_IRQ_DISARMING        2u
#define WAFFLE_IPA_IRQ_STORM_LIMIT      32u
#define WAFFLE_IPA_IRQ_STORM_WINDOW_MS  100u
#define WAFFLE_IPA_IRQ_WAIT_MS          250u
#define WAFFLE_IPA_IRQ_DEFAULT_MODT     4u      /* 4 x 31.25 us = 125 us max IRQ coalescing */
#define WAFFLE_IPA_IRQ_DEFAULT_MODC     16u     /* wake on 16 completions or 125 us */

#define WAFFLE_IPA_SMMU_AP_SID          0x4a0u
#define WAFFLE_IPA_SMMU_WLAN_SID        0x4a1u
#define WAFFLE_IPA_SMMU_UC_SID          0x4a2u
#define WAFFLE_IPA_SMMU_11AD_SID        0x4a4u

#define WAFFLE_MPSS_REGION_PHYS         0x8bc00000ULL
#define WAFFLE_MPSS_REGION_SIZE         0x0f400000ULL
#define WAFFLE_MPSS_DTB_PHYS            0x9b000000ULL
#define WAFFLE_MPSS_DTB_SIZE            0x00080000ULL

/* SM8650 live-dts.txt qcom,svs2 = <0 0  0 0x13d620  0 0x12c00> (llcc_to_ebi1=1300000, appss_to_ipa=76800). */
#define WAFFLE_IPA_SVS2_MC0_KBPS        1300000u
#define WAFFLE_IPA_SVS2_MC0_DIV         4u
#define WAFFLE_IPA_SVS2_CN0_KBPS        76800u
#define WAFFLE_IPA_MDT_MAX_SEG_CHECK    16u

_Static_assert(WAFFLE_MPSS_REGION_PHYS + WAFFLE_MPSS_REGION_SIZE == WAFFLE_MPSS_DTB_PHYS,
    "SM8650 MPSS and DTB carveouts must abut cleanly");
_Static_assert(WAFFLE_MPSS_DTB_PHYS + WAFFLE_MPSS_DTB_SIZE == WAFFLE_IPA_FW_REGION_PHYS,
    "SM8650 DTB and ipa_fw_region must abut cleanly");
_Static_assert(WAFFLE_IPA_FW_REGION_PHYS + WAFFLE_IPA_FW_REGION_SIZE == WAFFLE_IPA_GSI_REGION_PHYS,
    "SM8650 ipa_fw_region and ipa_gsi_region must abut cleanly");
_Static_assert(WAFFLE_IPA_GSI_REGION_PHYS == IPA_GSI_MEM_PHYS &&
    WAFFLE_IPA_GSI_REGION_SIZE == IPA_GSI_MEM_SIZE,
    "SM8650 ipa_gsi_region must match shared PAS 15 staging constants");
_Static_assert(WAFFLE_IPA_PAS_ID == IPA_PAS_ID, "SM8650 IPA PAS ID must be 15");
_Static_assert(WAFFLE_IPA_REG_PHYS == IPA_REG_PHYS && WAFFLE_IPA_GSI_PHYS == IPA_GSI_PHYS,
    "SM8650 IPA/GSI register bases must match IPA 5.5 common window");
_Static_assert(WAFFLE_IPA_SMMU_AP_SID == IPA_SMMU_AP_SID &&
    WAFFLE_IPA_SMMU_UC_SID == IPA_SMMU_UC_SID,
    "SM8650 IPA AP/uC SMMU SIDs must match 0x4a0/0x4a2");
_Static_assert(WAFFLE_GSI_IRQ_INTID == 464u,
    "SM8650 GSI IRQ INTID must be 464 (SPI 432 + 32)");

enum waffle_ipa_mode {
	WAFFLE_IPA_MODE_OFF   = 0,      /* default: completely inactive on waffle */
	WAFFLE_IPA_MODE_PROBE = 1,      /* waffle_ipa=1: strictly read-only probe */
	WAFFLE_IPA_MODE_FULL  = 2,      /* waffle_ipa=2: full SM8650 IPA v5.5 bring-up */
};

static inline enum waffle_ipa_mode
waffle_ipa_parse_mode(bool present, uint32_t raw_arg)
{
	if (!present) {
		return WAFFLE_IPA_MODE_OFF;
	}
	if (raw_arg == 1u) {
		return WAFFLE_IPA_MODE_PROBE;
	}
	if (raw_arg == 2u) {
		return WAFFLE_IPA_MODE_FULL;
	}
	return WAFFLE_IPA_MODE_OFF;
}

static inline bool
waffle_ipa_check_memmap(void)
{
	const struct ipa_mem_part_cfg *mp = &ipa_mem_part_waffle;

	if (WAFFLE_IPA_FW_REGION_PHYS + WAFFLE_IPA_FW_REGION_SIZE > WAFFLE_IPA_GSI_REGION_PHYS) {
		return false;
	}
	if (WAFFLE_IPA_REG_PHYS < WAFFLE_IPA_WRAPPER_PHYS ||
	    WAFFLE_IPA_REG_SIZE > 0x00100000ULL) {
		return false;
	}
	if (mp->fnr_q6_count != 52u || mp->fnr_q6_size != 0x340u || mp->fnr_q6_end != 179u) {
		return false;
	}
	if (mp->stats_drop_ofst != 0x3870u || mp->modem_mem_ofst != 0x3898u ||
	    mp->pdn_config_ofst != 0x4ee8u || mp->pdn_config_size != 0x0100u ||
	    mp->end_ofst != 0x4fe8u || mp->q6_smem_size != 0xb000u) {
		return false;
	}
	if (mp->stats_drop_ofst + mp->stats_drop_size + 8u != mp->modem_mem_ofst ||
	    mp->pdn_config_ofst + mp->pdn_config_size != mp->end_ofst) {
		return false;
	}
	return true;
}

struct waffle_ipa_elf_info {
	bool     valid;
	bool     reloc;
	uint32_t phnum;
	uint32_t loadable_segs;
	uint32_t file_segs;
	uint32_t lowest_paddr;
	uint64_t highest_off;
	uint64_t span;
	uint64_t image_span;
	uint8_t  file_seg_idx[WAFFLE_IPA_MDT_MAX_SEG_CHECK];
	uint32_t file_seg_sz[WAFFLE_IPA_MDT_MAX_SEG_CHECK];
};

/*
 * Pure ELF32 header validator for ipa_fws.mdt (matches annibale_ipa_mdt.inc rules without
 * issuing any TrustZone SMC or carveout write).
 */
static inline bool
waffle_ipa_validate_mdt_elf(const uint8_t *buf, uint64_t sz, uint64_t region_size,
    struct waffle_ipa_elf_info *out)
{
	struct waffle_ipa_elf_info info = { 0 };
	uint32_t lowest = ~0u;

	if (out != NULL) {
		*out = info;
	}
	if (buf == NULL || sz < 52u || sz > IPA_TZ_HDR_SLOT_SZ || region_size == 0) {
		return false;
	}
	uint32_t phnum = (uint32_t)buf[44] | ((uint32_t)buf[45] << 8);
	if (memcmp(buf, "\177ELF\1", 5u) != 0 || phnum < 2u || phnum > 128u ||
	    52ULL + (uint64_t)phnum * 32ULL > sz) {
		return false;
	}
	info.phnum = phnum;
	for (uint32_t i = 0; i < phnum; i++) {
		struct ipa_elf32_phdr ph;
		memcpy(&ph, buf + 52u + i * 32u, sizeof(ph));
		if (ph.type != 1u || ((ph.flags >> 24) & 7u) == 2u || ph.memsz == 0u) {
			continue;
		}
		if ((ph.flags & (1u << 27)) != 0u) {
			info.reloc = true;
		}
		if (ph.paddr < lowest) {
			lowest = ph.paddr;
		}
	}
	if (lowest == ~0u || !info.reloc || (lowest & 0xfffu) != 0u) {
		return false;
	}
	info.lowest_paddr = lowest;
	for (uint32_t i = 0; i < phnum; i++) {
		struct ipa_elf32_phdr ph;
		memcpy(&ph, buf + 52u + i * 32u, sizeof(ph));
		if (ph.type != 1u || ((ph.flags >> 24) & 7u) == 2u || ph.memsz == 0u) {
			continue;
		}
		if (ph.paddr < lowest || ph.filesz > ph.memsz ||
		    (uint64_t)(ph.paddr - lowest) + ph.memsz > region_size) {
			return false;
		}
		info.loadable_segs++;
		if (ph.filesz > 0u) {
			if (info.file_segs < WAFFLE_IPA_MDT_MAX_SEG_CHECK) {
				info.file_seg_idx[info.file_segs] = (uint8_t)i;
				info.file_seg_sz[info.file_segs] = ph.filesz;
			}
			info.file_segs++;
		}
		uint64_t end_off = (uint64_t)(ph.paddr - lowest) + ph.memsz;
		if (end_off > info.highest_off) {
			info.highest_off = end_off;
		}
	}
	uint64_t end = ((uint64_t)lowest + info.highest_off + 0xfffULL) & ~0xfffULL;
	info.span = (info.highest_off + 0xfffULL) & ~0xfffULL;
	info.image_span = end - lowest;
	if (info.span == 0u || info.span > region_size || info.image_span > region_size) {
		return false;
	}
	info.valid = true;
	if (out != NULL) {
		*out = info;
	}
	return true;
}

/* SM8650 (pineapple) IPA SVS2 active-set BCM descriptors. */
struct waffle_ipa_bcm_spec {
	const char *name;
	uint32_t    kbps;       /* >0: scale via annibale_rpmh_bcm_kbps(name, kbps, divisor) */
	uint32_t    divisor;
	uint32_t    vote_x;
	uint32_t    vote_y;
	bool        keepalive;
	bool        required;
};

static const struct waffle_ipa_bcm_spec waffle_ipa_svs2_bcms[] = {
	/* llcc_to_ebi1: 1,300,000 kB/s peak on SLAVE_EBI1 (buswidth 4). */
	{ "MC0", WAFFLE_IPA_SVS2_MC0_KBPS, WAFFLE_IPA_SVS2_MC0_DIV, 1u, 1u, true,  true  },
	/* ipa_to_llcc / LLCC floor. */
	{ "SH0", 0u,                       0u,                      1u, 1u, true,  true  },
	/* chm_apps / qns_gem_noc_cnoc enable mask (optional if absent on SKU). */
	{ "SH1", 0u,                       0u,                      0u, 1u, false, false },
	/* qns_gemnoc_sf floor (optional if absent on SKU). */
	{ "SN0", 0u,                       0u,                      1u, 1u, true,  false },
	/* appss_to_ipa / qnm_gemnoc_cnoc config path enable mask floor. */
	{ "CN0", 0u,                       0u,                      0u, 1u, true,  true  },
};

struct waffle_ipa_power_ops {
	uint32_t (*cmd_db_lookup)(const char *name, const uint8_t **data_out, uint32_t *len_out);
	uint32_t (*bcm_kbps)(const char *name, uint64_t kbps, uint32_t divisor);
	bool     (*bcm_request)(uint32_t client, const char *name, uint32_t vote_x,
	    uint32_t vote_y, bool keepalive);
};

/*
 * Dynamic CMD_DB SM8650 IPA power acquire: validates IP0 and required BCMs BEFORE committing
 * any RPMh vote or flipping *power_started_out, then votes SVS2 ICC paths before IP0 120 MHz.
 */
static int
waffle_ipa_power_acquire_with(const struct waffle_ipa_power_ops *ops, uint32_t client,
    bool *power_started_out, uint32_t *ip0_vote_out, uint32_t *mc0_peak_out)
{
	const uint8_t *aux = NULL;
	uint32_t len = 0;

	if (ops == NULL || ops->cmd_db_lookup == NULL || ops->bcm_kbps == NULL ||
	    ops->bcm_request == NULL) {
		return EINVAL;
	}
	uint32_t ip0_addr = ops->cmd_db_lookup("IP0", &aux, &len);
	uint32_t ip0_vote = ipa_ip0_vote(ip0_addr, aux, len);
	if (ip0_vote == 0u) {
		return EINVAL;
	}

	uint32_t votes_y[sizeof(waffle_ipa_svs2_bcms) / sizeof(waffle_ipa_svs2_bcms[0])] = { 0 };
	bool present[sizeof(waffle_ipa_svs2_bcms) / sizeof(waffle_ipa_svs2_bcms[0])] = { 0 };
	uint32_t mc0_peak = 0u;

	for (unsigned i = 0; i < sizeof(waffle_ipa_svs2_bcms) / sizeof(waffle_ipa_svs2_bcms[0]); i++) {
		const struct waffle_ipa_bcm_spec *s = &waffle_ipa_svs2_bcms[i];
		const uint8_t *baux = NULL;
		uint32_t blen = 0;
		uint32_t baddr = ops->cmd_db_lookup(s->name, &baux, &blen);
		bool is_bcm = baddr != 0u && (((baddr >> 16) & 7u) == 5u) && baux != NULL && blen == 8u;
		if (!is_bcm) {
			if (s->required) {
				return EIO;
			}
			continue;
		}
		uint32_t y = s->vote_y;
		if (s->kbps != 0u) {
			y = ops->bcm_kbps(s->name, s->kbps, s->divisor);
			if (y == 0u) {
				return EIO;
			}
			if (i == 0u) {
				mc0_peak = y;
			}
		}
		present[i] = true;
		votes_y[i] = y;
	}

	if (ip0_vote_out != NULL) {
		*ip0_vote_out = ip0_vote;
	}
	if (mc0_peak_out != NULL) {
		*mc0_peak_out = mc0_peak;
	}
	if (power_started_out != NULL) {
		__atomic_store_n(power_started_out, true, __ATOMIC_RELEASE);
	}

	for (unsigned i = 0; i < sizeof(waffle_ipa_svs2_bcms) / sizeof(waffle_ipa_svs2_bcms[0]); i++) {
		if (!present[i]) {
			continue;
		}
		const struct waffle_ipa_bcm_spec *s = &waffle_ipa_svs2_bcms[i];
		if (!ops->bcm_request(client, s->name, s->vote_x, votes_y[i], s->keepalive)) {
			return EIO;
		}
	}
	if (!ops->bcm_request(client, "IP0", 0u, ip0_vote, false)) {
		return EIO;
	}
	return 0;
}

#ifdef KERNEL

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge,
    void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);
extern void gic_v3_spi_detach(uint32_t intid);
extern uint64_t gic_v3_spi_count(uint32_t intid);
extern bool gic_v3_spi_state(uint32_t intid, unsigned *enabled, unsigned *pending);
extern int gic_v3_spi_route_report(uint32_t intid, const char *label, char *text, unsigned size);
extern void thread_set_thread_name(thread_t thread, const char *name);

static struct {
	bool     cfg_enabled;         /* boot-arg waffle_ipa_irq (default 1 on waffle) */
	uint16_t modt;                /* boot-arg waffle_ipa_modt (default WAFFLE_IPA_IRQ_DEFAULT_MODT) */
	uint8_t  modc;                /* boot-arg waffle_ipa_modc (default WAFFLE_IPA_IRQ_DEFAULT_MODC) */
	bool     enabled;             /* IRQ mode enabled for current active session */
	bool     hw_enabled;          /* GSI IEOB masks active on clocked hardware */
	bool     attached;            /* SPI 464 attached in GICv3 */
	bool     stopping;            /* teardown in progress */
	bool     storm_fallback;      /* storm guard latched -> fallback to polling */
	bool     thread_started;      /* "waffle-ipa-irq" spawned once, reused across SSR */
	uint32_t state;               /* WAFFLE_IPA_IRQ_DISARMED / ARMED / DISARMING */
	uint32_t fired;               /* ISR latched wakeup */
	uint32_t in_isr;              /* active ISR invocations */
	uint32_t unarmed_streak;      /* consecutive unarmed ISRs */
	uint64_t hard_cnt;            /* total ISR invocations */
	uint64_t wake_cnt;            /* worker wakeups from IRQ */
	uint64_t drain_rounds;        /* non-empty drain cycles */
	uint64_t spurious_cnt;        /* empty IRQ wakeups */
	uint64_t unarmed_cnt;         /* ISRs observed while DISARMED */
	uint64_t inline_reclaim_gen;  /* bumped whenever inline TX reclaim advances evt_rp */
	uint64_t session_gen;         /* incremented on every waffle_ipa_irq_start() */
	uint64_t storm_win_start;     /* mach_absolute_time() start of 100ms storm window */
	uint32_t spurious_streak;     /* empty IRQs inside current 100ms window */
} waffle_ipa_irq = {
	.cfg_enabled = true,
	.modt = WAFFLE_IPA_IRQ_DEFAULT_MODT,
	.modc = WAFFLE_IPA_IRQ_DEFAULT_MODC,
};
static uint32_t waffle_ipa_irq_event;
/* Serializes start / stop / storm-fallback attach+detach (strictly outside ipa_evt_lock). */
static LCK_MTX_DECLARE(waffle_ipa_irq_ctl_lock, &ipa_lck_grp);

static void
waffle_ipa_note_inline_reclaim(void)
{
	__atomic_fetch_add(&waffle_ipa_irq.inline_reclaim_gen, 1u, __ATOMIC_RELEASE);
}

static void
waffle_ipa_irq_mod_cfg(uint16_t *modt_out, uint8_t *modc_out)
{
	if (modt_out != NULL) {
		*modt_out = waffle_ipa_irq.modt;
	}
	if (modc_out != NULL) {
		*modc_out = waffle_ipa_irq.modc;
	}
}

static bool
waffle_ipa_irq_active(void)
{
	return __atomic_load_n(&waffle_ipa_irq.enabled, __ATOMIC_ACQUIRE) &&
	       __atomic_load_n(&waffle_ipa_irq.attached, __ATOMIC_ACQUIRE) &&
	       !__atomic_load_n(&waffle_ipa_irq.stopping, __ATOMIC_ACQUIRE) &&
	       !__atomic_load_n(&waffle_ipa_irq.storm_fallback, __ATOMIC_ACQUIRE);
}

/*
 * Hard-IRQ top-half for GICv3 SPI 432 (INTID 464, level-high).
 * Lock-free and MMIO-free on IPA/GSI: masks SPI at GICD and wakes "waffle-ipa-irq".
 */
static void
waffle_ipa_gsi_isr(__unused void *ctx, uint32_t intid)
{
	__atomic_fetch_add(&waffle_ipa_irq.in_isr, 1u, __ATOMIC_ACQ_REL);
	uint32_t expected = WAFFLE_IPA_IRQ_ARMED;
	bool was_armed = __atomic_compare_exchange_n(&waffle_ipa_irq.state, &expected,
	    WAFFLE_IPA_IRQ_DISARMED, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
	gic_v3_spi_mask(intid);
	__atomic_fetch_add(&waffle_ipa_irq.hard_cnt, 1u, __ATOMIC_RELAXED);
	if (was_armed) {
		__atomic_store_n(&waffle_ipa_irq.unarmed_streak, 0u, __ATOMIC_RELAXED);
		__atomic_store_n(&waffle_ipa_irq.fired, 1u, __ATOMIC_RELEASE);
		__atomic_fetch_sub(&waffle_ipa_irq.in_isr, 1u, __ATOMIC_RELEASE);
		thread_wakeup((event_t)&waffle_ipa_irq_event);
		return;
	}
	__atomic_fetch_sub(&waffle_ipa_irq.in_isr, 1u, __ATOMIC_RELEASE);
	if (expected == WAFFLE_IPA_IRQ_DISARMING) {
		__atomic_store_n(&waffle_ipa_irq.unarmed_streak, 0u, __ATOMIC_RELAXED);
		return;
	}
	__atomic_fetch_add(&waffle_ipa_irq.unarmed_cnt, 1u, __ATOMIC_RELAXED);
	if (__atomic_add_fetch(&waffle_ipa_irq.unarmed_streak, 1u, __ATOMIC_RELAXED) >=
	    WAFFLE_IPA_IRQ_STORM_LIMIT) {
		__atomic_store_n(&waffle_ipa_irq.storm_fallback, true, __ATOMIC_RELEASE);
		thread_wakeup((event_t)&waffle_ipa_irq_event);
	}
}

/* Caller holds ipa_evt_lock and has verified ipa_gsi_vbase != 0. */
static bool
ipa_rx_ring_has_pending(const struct ipa_rx_ring *r)
{
	if (r == NULL || r->evt_va == NULL || r->evt_len == 0u) {
		return false;
	}
	uint64_t boundary = ipa_gsi_rd(GSI_REG_EV_CNTXT_4(r->evt_id)) |
	    ((uint64_t)ipa_gsi_rd(GSI_REG_EV_CNTXT_5(r->evt_id)) << 32);
	if (boundary < r->evt_pa || boundary >= r->evt_pa + r->evt_len ||
	    (boundary & 15u) != 0u) {
		return false;
	}
	return boundary != r->evt_rp;
}

static bool
waffle_ipa_irq_arm(void)
{
	const uint32_t ev_bit = 1u << IPA_GSI_WAN_EVT_RING;

	lck_mtx_lock(&ipa_evt_lock);
	if (!__atomic_load_n(&ipa_data_is_ready, __ATOMIC_ACQUIRE) ||
	    ipa_gsi_vbase == 0 ||
	    !__atomic_load_n(&waffle_ipa_irq.enabled, __ATOMIC_ACQUIRE) ||
	    !__atomic_load_n(&waffle_ipa_irq.attached, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&waffle_ipa_irq.stopping, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&waffle_ipa_irq.storm_fallback, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&waffle_ipa_irq.in_isr, __ATOMIC_ACQUIRE) != 0u) {
		lck_mtx_unlock(&ipa_evt_lock);
		return false;
	}
	if (ipa_rx_ring_has_pending(&ipa_rx_ring)) {
		lck_mtx_unlock(&ipa_evt_lock);
		return false;
	}
	uint32_t ieob = ipa_gsi_rd(GSI_REG_SRC_IEOB_IRQ);
	if ((ieob & ev_bit) != 0u) {
		ipa_gsi_wr(GSI_REG_SRC_IEOB_IRQ_CLR, ieob);
		(void)ipa_gsi_rd(GSI_REG_SRC_IEOB_IRQ);
		lck_mtx_unlock(&ipa_evt_lock);
		return false;
	}
	if ((ipa_gsi_rd(GSI_REG_SRC_IEOB_IRQ) & ev_bit) != 0u ||
	    (ipa_gsi_rd(GSI_REG_CNTXT_TYPE_IRQ) & GSI_TYPE_IRQ_IEOB) != 0u ||
	    ipa_rx_ring_has_pending(&ipa_rx_ring)) {
		lck_mtx_unlock(&ipa_evt_lock);
		return false;
	}
	__atomic_store_n(&waffle_ipa_irq.fired, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&waffle_ipa_irq.state, WAFFLE_IPA_IRQ_ARMED, __ATOMIC_RELEASE);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	gic_v3_spi_unmask(WAFFLE_GSI_IRQ_INTID);
	lck_mtx_unlock(&ipa_evt_lock);
	return true;
}

static bool
waffle_ipa_irq_disarm(void)
{
	uint32_t expected = WAFFLE_IPA_IRQ_ARMED;
	if (__atomic_compare_exchange_n(&waffle_ipa_irq.state, &expected,
	    WAFFLE_IPA_IRQ_DISARMING, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		gic_v3_spi_mask(WAFFLE_GSI_IRQ_INTID);
		__atomic_store_n(&waffle_ipa_irq.state, WAFFLE_IPA_IRQ_DISARMED, __ATOMIC_RELEASE);
	} else {
		gic_v3_spi_mask(WAFFLE_GSI_IRQ_INTID);
	}
	for (unsigned w = 0u; w < 20u && __atomic_load_n(&waffle_ipa_irq.in_isr, __ATOMIC_ACQUIRE) != 0u; w++) {
		delay_for_interval(10u, NSEC_PER_USEC);
	}
	return __atomic_exchange_n(&waffle_ipa_irq.fired, 0u, __ATOMIC_ACQ_REL) != 0u;
}

static void
waffle_ipa_irq_trigger_storm_fallback(const char *reason, uint64_t expected_gen)
{
	lck_mtx_lock(&waffle_ipa_irq_ctl_lock);
	if (expected_gen != 0u &&
	    expected_gen != __atomic_load_n(&waffle_ipa_irq.session_gen, __ATOMIC_ACQUIRE)) {
		lck_mtx_unlock(&waffle_ipa_irq_ctl_lock);
		return;
	}
	__atomic_store_n(&waffle_ipa_irq.storm_fallback, true, __ATOMIC_RELEASE);
	__atomic_store_n(&waffle_ipa_irq.enabled, false, __ATOMIC_RELEASE);
	__atomic_store_n(&waffle_ipa_irq.state, WAFFLE_IPA_IRQ_DISARMING, __ATOMIC_RELEASE);
	if (__atomic_exchange_n(&waffle_ipa_irq.attached, false, __ATOMIC_ACQ_REL)) {
		gic_v3_spi_detach(WAFFLE_GSI_IRQ_INTID);
	} else {
		gic_v3_spi_mask(WAFFLE_GSI_IRQ_INTID);
	}
	__atomic_store_n(&waffle_ipa_irq.state, WAFFLE_IPA_IRQ_DISARMED, __ATOMIC_RELEASE);
	lck_mtx_lock(&ipa_evt_lock);
	if (ipa_gsi_vbase != 0 && __atomic_load_n(&ipa_power_started, __ATOMIC_ACQUIRE) &&
	    __atomic_load_n(&waffle_ipa_irq.hw_enabled, __ATOMIC_ACQUIRE)) {
		annibale_gsi_irq_quiesce_hw();
		__atomic_store_n(&waffle_ipa_irq.hw_enabled, false, __ATOMIC_RELEASE);
	}
	lck_mtx_unlock(&ipa_evt_lock);
	lck_mtx_unlock(&waffle_ipa_irq_ctl_lock);
	printf("annibale-ipa: waffle GSI IRQ storm fallback (%s; hard=%llu spurious=%llu unarmed=%llu); reverting to polling\n",
	    reason,
	    (unsigned long long)__atomic_load_n(&waffle_ipa_irq.hard_cnt, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&waffle_ipa_irq.spurious_cnt, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&waffle_ipa_irq.unarmed_cnt, __ATOMIC_RELAXED));
}

static bool
waffle_ipa_irq_drain_once(bool was_irq, uint64_t reclaim_gen_before)
{
	uint64_t sess_gen = __atomic_load_n(&waffle_ipa_irq.session_gen, __ATOMIC_ACQUIRE);
	if (!__atomic_load_n(&ipa_data_is_ready, __ATOMIC_ACQUIRE)) {
		return false;
	}
	if (__atomic_load_n(&waffle_ipa_irq.storm_fallback, __ATOMIC_ACQUIRE)) {
		if (__atomic_load_n(&waffle_ipa_irq.attached, __ATOMIC_ACQUIRE) ||
		    __atomic_load_n(&waffle_ipa_irq.enabled, __ATOMIC_ACQUIRE)) {
			waffle_ipa_irq_trigger_storm_fallback("unarmed-isr", sess_gen);
		}
		return false;
	}

	bool ring_moved = false;
	unsigned rx_drained = 0u;
	lck_mtx_lock(&ipa_evt_lock);
	if (__atomic_load_n(&ipa_data_is_ready, __ATOMIC_ACQUIRE) &&
	    ipa_rx_ring.evt_va != NULL && ipa_gsi_vbase != 0) {
		struct ipa_rx_batch rx_batch = { 0 };
		ipa_rx_active_batch = &rx_batch;
		for (unsigned batch = 0u; batch < 16u; batch++) {
			uint64_t rp_before = ipa_rx_ring.evt_rp;
			unsigned n = ipa_gsi_evt_poll(&ipa_rx_ring, ipa_data_rx_feed, &ipa_data_dispatch);
			bool moved = (ipa_rx_ring.evt_rp != rp_before);
			if (moved) {
				ring_moved = true;
			}
			rx_drained += n;
			if (!moved && n == 0u) {
				break;
			}
		}
		ipa_rx_active_batch = NULL;
		(void)ipa_rx_pending_enqueue(&rx_batch);
	}
	lck_mtx_unlock(&ipa_evt_lock);

	if (ring_moved || rx_drained != 0u) {
		__atomic_fetch_add(&waffle_ipa_irq.drain_rounds, 1u, __ATOMIC_RELAXED);
		ipa_note_activity();
		ipa_rx_pending_flush(false);
	}

	if (was_irq) {
		__atomic_fetch_add(&waffle_ipa_irq.wake_cnt, 1u, __ATOMIC_RELAXED);
		uint64_t reclaim_gen_after =
		    __atomic_load_n(&waffle_ipa_irq.inline_reclaim_gen, __ATOMIC_ACQUIRE);
		if (ring_moved || rx_drained != 0u || reclaim_gen_after != reclaim_gen_before) {
			waffle_ipa_irq.spurious_streak = 0u;
			waffle_ipa_irq.storm_win_start = 0u;
		} else {
			__atomic_fetch_add(&waffle_ipa_irq.spurious_cnt, 1u, __ATOMIC_RELAXED);
			uint64_t now = mach_absolute_time();
			uint64_t win_abs = 0;
			nanoseconds_to_absolutetime(
			    (uint64_t)WAFFLE_IPA_IRQ_STORM_WINDOW_MS * NSEC_PER_MSEC, &win_abs);
			if (waffle_ipa_irq.spurious_streak == 0u ||
			    now < waffle_ipa_irq.storm_win_start ||
			    now - waffle_ipa_irq.storm_win_start >= win_abs) {
				waffle_ipa_irq.storm_win_start = now;
				waffle_ipa_irq.spurious_streak = 1u;
			} else {
				waffle_ipa_irq.spurious_streak++;
			}
			if (waffle_ipa_irq.spurious_streak >= WAFFLE_IPA_IRQ_STORM_LIMIT) {
				waffle_ipa_irq_trigger_storm_fallback("spurious-ieob", sess_gen);
			}
		}
	}
	return ring_moved || rx_drained != 0u;
}

/* Dedicated GSI IRQ worker thread ("waffle-ipa-irq"): never acquires ipa_bringup_lock. */
static void
waffle_ipa_irq_thread(__unused void *arg, __unused wait_result_t wres)
{
	thread_set_thread_name(current_thread(), "waffle-ipa-irq");
	unsigned arm_spin = 0u;

	for (;;) {
		uint64_t loop_gen = __atomic_load_n(&waffle_ipa_irq.session_gen, __ATOMIC_ACQUIRE);
		if (__atomic_load_n(&waffle_ipa_irq.storm_fallback, __ATOMIC_ACQUIRE)) {
			if (__atomic_load_n(&waffle_ipa_irq.attached, __ATOMIC_ACQUIRE) ||
			    __atomic_load_n(&waffle_ipa_irq.enabled, __ATOMIC_ACQUIRE)) {
				waffle_ipa_irq_trigger_storm_fallback("unarmed-isr", loop_gen);
			}
		}
		if (!__atomic_load_n(&ipa_data_is_ready, __ATOMIC_ACQUIRE) ||
		    !waffle_ipa_irq_active()) {
			arm_spin = 0u;
			assert_wait_timeout((event_t)&waffle_ipa_irq_event, THREAD_UNINT,
			    WAFFLE_IPA_IRQ_WAIT_MS, NSEC_PER_MSEC);
			if (__atomic_load_n(&ipa_data_is_ready, __ATOMIC_ACQUIRE) &&
			    waffle_ipa_irq_active()) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
			continue;
		}

		uint64_t sess_gen = __atomic_load_n(&waffle_ipa_irq.session_gen, __ATOMIC_ACQUIRE);
		uint64_t reclaim_gen_before =
		    __atomic_load_n(&waffle_ipa_irq.inline_reclaim_gen, __ATOMIC_ACQUIRE);
		bool armed = waffle_ipa_irq_arm();
		bool was_irq = false;
		if (armed) {
			arm_spin = 0u;
			assert_wait_timeout((event_t)&waffle_ipa_irq_event, THREAD_UNINT,
			    WAFFLE_IPA_IRQ_WAIT_MS, NSEC_PER_MSEC);
			if (__atomic_load_n(&waffle_ipa_irq.fired, __ATOMIC_ACQUIRE) != 0u ||
			    __atomic_load_n(&waffle_ipa_irq.stopping, __ATOMIC_ACQUIRE) ||
			    __atomic_load_n(&waffle_ipa_irq.storm_fallback, __ATOMIC_ACQUIRE) ||
			    !__atomic_load_n(&ipa_data_is_ready, __ATOMIC_ACQUIRE)) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
			was_irq = waffle_ipa_irq_disarm();
		} else {
			arm_spin++;
		}

		bool drained = waffle_ipa_irq_drain_once(was_irq, reclaim_gen_before);
		bool reclaimed = __atomic_load_n(&waffle_ipa_irq.inline_reclaim_gen, __ATOMIC_ACQUIRE) !=
		    reclaim_gen_before;
		if (drained || reclaimed) {
			arm_spin = 0u;
		} else if (!armed && arm_spin >= WAFFLE_IPA_IRQ_STORM_LIMIT) {
			waffle_ipa_irq_trigger_storm_fallback("stuck-ieob", sess_gen);
			arm_spin = 0u;
		}
	}
}

static void
waffle_ipa_irq_start(void)
{
	if (!waffle_ipa_irq.cfg_enabled) {
		printf("annibale-ipa: waffle GSI IRQ disabled via boot-arg waffle_ipa_irq=0 (using polling)\n");
		return;
	}
	if (ipa_gsi_vbase == 0 || !__atomic_load_n(&ipa_power_started, __ATOMIC_ACQUIRE)) {
		return;
	}

	lck_mtx_lock(&waffle_ipa_irq_ctl_lock);
	__atomic_fetch_add(&waffle_ipa_irq.session_gen, 1u, __ATOMIC_ACQ_REL);
	__atomic_store_n(&waffle_ipa_irq.stopping, false, __ATOMIC_RELEASE);
	__atomic_store_n(&waffle_ipa_irq.storm_fallback, false, __ATOMIC_RELEASE);
	__atomic_store_n(&waffle_ipa_irq.fired, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&waffle_ipa_irq.unarmed_streak, 0u, __ATOMIC_RELEASE);
	waffle_ipa_irq.spurious_streak = 0u;
	waffle_ipa_irq.storm_win_start = 0u;

	/* Quiesce GSI IRQ sources before attaching SPI 464 so the level wire starts de-asserted. */
	lck_mtx_lock(&ipa_evt_lock);
	annibale_gsi_irq_quiesce_hw();
	__atomic_store_n(&waffle_ipa_irq.hw_enabled, false, __ATOMIC_RELEASE);
	lck_mtx_unlock(&ipa_evt_lock);

	if (!__atomic_load_n(&waffle_ipa_irq.attached, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&waffle_ipa_irq.state, WAFFLE_IPA_IRQ_DISARMING, __ATOMIC_RELEASE);
		kern_return_t kr = gic_v3_spi_attach(WAFFLE_GSI_IRQ_INTID, false,
		    waffle_ipa_gsi_isr, NULL);
		if (kr != KERN_SUCCESS) {
			__atomic_store_n(&waffle_ipa_irq.state, WAFFLE_IPA_IRQ_DISARMED, __ATOMIC_RELEASE);
			lck_mtx_unlock(&waffle_ipa_irq_ctl_lock);
			printf("annibale-ipa: waffle GSI IRQ attach intid=%u failed kr=%d; falling back to polling\n",
			    WAFFLE_GSI_IRQ_INTID, (int)kr);
			return;
		}
		gic_v3_spi_mask(WAFFLE_GSI_IRQ_INTID);
		__atomic_store_n(&waffle_ipa_irq.state, WAFFLE_IPA_IRQ_DISARMED, __ATOMIC_RELEASE);
		__atomic_store_n(&waffle_ipa_irq.attached, true, __ATOMIC_RELEASE);
	}

	if (!waffle_ipa_irq.thread_started) {
		thread_t th = THREAD_NULL;
		if (kernel_thread_start(waffle_ipa_irq_thread, NULL, &th) != KERN_SUCCESS) {
			if (__atomic_exchange_n(&waffle_ipa_irq.attached, false, __ATOMIC_ACQ_REL)) {
				gic_v3_spi_detach(WAFFLE_GSI_IRQ_INTID);
			}
			lck_mtx_unlock(&waffle_ipa_irq_ctl_lock);
			printf("annibale-ipa: waffle GSI IRQ worker thread start failed; falling back to polling\n");
			return;
		}
		thread_deallocate(th);
		waffle_ipa_irq.thread_started = true;
	}

	lck_mtx_lock(&ipa_evt_lock);
	annibale_gsi_evt_ring_set_mod(IPA_GSI_WAN_EVT_RING, waffle_ipa_irq.modt, waffle_ipa_irq.modc);
	annibale_gsi_irq_enable_ev(IPA_GSI_WAN_EVT_RING);
	__atomic_store_n(&waffle_ipa_irq.hw_enabled, true, __ATOMIC_RELEASE);
	lck_mtx_unlock(&ipa_evt_lock);

	__atomic_store_n(&waffle_ipa_irq.enabled, true, __ATOMIC_RELEASE);
	lck_mtx_unlock(&waffle_ipa_irq_ctl_lock);
	thread_wakeup((event_t)&waffle_ipa_irq_event);
	printf("annibale-ipa: waffle GSI IRQ active (intid=%u level-high modt=%u modc=%u)\n",
	    WAFFLE_GSI_IRQ_INTID, (unsigned)waffle_ipa_irq.modt, (unsigned)waffle_ipa_irq.modc);
}

static void
waffle_ipa_irq_stop(void)
{
	lck_mtx_lock(&waffle_ipa_irq_ctl_lock);
	__atomic_fetch_add(&waffle_ipa_irq.session_gen, 1u, __ATOMIC_ACQ_REL);
	__atomic_store_n(&waffle_ipa_irq.stopping, true, __ATOMIC_RELEASE);
	__atomic_store_n(&waffle_ipa_irq.enabled, false, __ATOMIC_RELEASE);
	__atomic_store_n(&waffle_ipa_irq.state, WAFFLE_IPA_IRQ_DISARMING, __ATOMIC_RELEASE);

	lck_mtx_lock(&ipa_evt_lock);
	if (ipa_gsi_vbase != 0 && __atomic_load_n(&ipa_power_started, __ATOMIC_ACQUIRE) &&
	    __atomic_load_n(&waffle_ipa_irq.hw_enabled, __ATOMIC_ACQUIRE)) {
		annibale_gsi_irq_quiesce_hw();
		__atomic_store_n(&waffle_ipa_irq.hw_enabled, false, __ATOMIC_RELEASE);
	}
	if (__atomic_load_n(&waffle_ipa_irq.attached, __ATOMIC_ACQUIRE)) {
		gic_v3_spi_mask(WAFFLE_GSI_IRQ_INTID);
	}
	lck_mtx_unlock(&ipa_evt_lock);

	if (__atomic_exchange_n(&waffle_ipa_irq.attached, false, __ATOMIC_ACQ_REL)) {
		gic_v3_spi_detach(WAFFLE_GSI_IRQ_INTID);
	}
	__atomic_store_n(&waffle_ipa_irq.state, WAFFLE_IPA_IRQ_DISARMED, __ATOMIC_RELEASE);
	__atomic_store_n(&waffle_ipa_irq.fired, 0u, __ATOMIC_RELEASE);
	lck_mtx_unlock(&waffle_ipa_irq_ctl_lock);
	thread_wakeup((event_t)&waffle_ipa_irq_event);
}

static struct {
	enum waffle_ipa_mode mode;
	bool     probe_done;
	bool     probe_ok;
	bool     memmap_ok;
	bool     warm_return_enabled;
	bool     lowdma_ok;
	uint64_t lowdma_pa;
	uint32_t ip0_addr;
	uint32_t ip0_vote;
	uint32_t mc0_peak;
	bool     smmu_probe_ok;
	uint32_t smmu_ap_slot, smmu_ap_bank, smmu_uc_slot, smmu_uc_bank;
	int64_t  pas15_rc;
	uint64_t pas15_sup;
	bool     mdt_ok;
	uint32_t mdt_segs;
	uint32_t mdt_segs_found;
	uint64_t mdt_sz;
	uint64_t mdt_span;
} waffle_ipa_state;

static int
waffle_ipa_power_acquire(void)
{
	static const struct waffle_ipa_power_ops kops = {
		.cmd_db_lookup = annibale_cmd_db_lookup,
		.bcm_kbps      = annibale_rpmh_bcm_kbps,
		.bcm_request   = annibale_rpmh_bcm_request,
	};
	uint32_t ip0_vote = 0, mc0_peak = 0;

	printf("annibale-ipa: waffle step POWER starting (SM8650 dynamic CMD_DB SVS2 ICC + IP0)\n");
	int rc = waffle_ipa_power_acquire_with(&kops, ANNIBALE_RPMH_CLIENT_MODEM,
	    &ipa_power_started, &ip0_vote, &mc0_peak);
	waffle_ipa_state.ip0_vote = ip0_vote;
	waffle_ipa_state.mc0_peak = mc0_peak;
	if (rc != 0) {
		printf("annibale-ipa: waffle step POWER failed rc=%d (mc0_peak=%u ip0_vote=%u)\n",
		    rc, mc0_peak, ip0_vote);
		return rc;
	}
	delay_for_interval(1, NSEC_PER_MSEC);
	printf("annibale-ipa: waffle step POWER ok (MC0 peak=%u SH0/CN0/IP0 vote=%u)\n",
	    mc0_peak, ip0_vote);
	return 0;
}

static void
waffle_ipa_log_cmd_db_bcm(const char *name)
{
	const uint8_t *aux = NULL;
	uint32_t len = 0;
	uint32_t addr = annibale_cmd_db_lookup(name, &aux, &len);

	if (addr == 0u || aux == NULL || len < 8u) {
		printf("annibale-ipa: waffle probe CMD_DB %s absent (addr=%#x len=%u)\n",
		    name, addr, len);
		return;
	}
	uint32_t unit = (uint32_t)aux[0] | ((uint32_t)aux[1] << 8) |
	    ((uint32_t)aux[2] << 16) | ((uint32_t)aux[3] << 24);
	uint32_t width = (uint32_t)aux[4] | ((uint32_t)aux[5] << 8);
	uint32_t vcd = aux[6];
	printf("annibale-ipa: waffle probe CMD_DB %s addr=%#x type=%u width=%u vcd=%u unit=%u\n",
	    name, addr, (addr >> 16) & 7u, width, vcd, unit);
}

/*
 * Stage 1 (waffle_ipa=1): strictly read-only hardware/memory/firmware probe.
 * Never votes clocks/ICCs, never writes apps_smmu SMR/CBAR, never authenticates PAS 15,
 * and never reads unclocked IPA/GSI MMIO (0x03f40000/0x03e04000) to avoid NOC SError.
 */
static void
waffle_ipa_probe_stage1(void)
{
	static const char *const probe_bcms[] = { "IP0", "MC0", "SH0", "SH1", "SN0", "SN3", "CN0", "ACV" };
	uint64_t low = 0, mb = 0, gsi_pa = 0;
	const uint8_t *ip0_aux = NULL;
	uint32_t ip0_len = 0;

	bool memmap_ok = waffle_ipa_check_memmap();
	bool lowdma_ok = PE_parse_boot_argn("lowdma", &low, sizeof(low)) &&
	    PE_parse_boot_argn("lowdma_mb", &mb, sizeof(mb)) &&
	    ipa_gsi_lowdma_pick_sz(low, mb, IPA_WAFFLE_GSI_RING_MEM_SIZE, &gsi_pa);

	for (unsigned i = 0; i < sizeof(probe_bcms) / sizeof(probe_bcms[0]); i++) {
		waffle_ipa_log_cmd_db_bcm(probe_bcms[i]);
	}
	uint32_t ip0_addr = annibale_cmd_db_lookup("IP0", &ip0_aux, &ip0_len);
	uint32_t ip0_vote = ipa_ip0_vote(ip0_addr, ip0_aux, ip0_len);
	uint32_t mc0_peak = annibale_rpmh_bcm_kbps("MC0", WAFFLE_IPA_SVS2_MC0_KBPS, WAFFLE_IPA_SVS2_MC0_DIV);

	struct ipa_smmu_map ap_m = { 0 }, uc_m = { 0 };
	if (ipa_smmu_ops == NULL) {
		annibale_ipa_smmu_register();
	}
	bool smmu_ok = ipa_smmu_probe_pair(ipa_smmu_ops, WAFFLE_IPA_SMMU_AP_SID,
	    WAFFLE_IPA_SMMU_UC_SID, &ap_m, &uc_m) == 0;

	uint64_t pas_sup = 0;
	int64_t pas_rc = annibale_tz_pas_is_supported(WAFFLE_IPA_PAS_ID, &pas_sup);

	uint64_t mdt_sz = 0, mdt_alloc = 0;
	uint8_t *mdt_buf = annibale_read_fw_file("ipa_fws.mdt", &mdt_sz, &mdt_alloc);
	struct waffle_ipa_elf_info elf = { 0 };
	bool mdt_ok = mdt_buf != NULL &&
	    waffle_ipa_validate_mdt_elf(mdt_buf, mdt_sz, WAFFLE_IPA_GSI_REGION_SIZE, &elf);
	uint32_t segs_found = 0;
	if (mdt_ok) {
		uint32_t check_n = elf.file_segs < WAFFLE_IPA_MDT_MAX_SEG_CHECK ?
		    elf.file_segs : WAFFLE_IPA_MDT_MAX_SEG_CHECK;
		for (uint32_t i = 0; i < check_n; i++) {
			char seg_name[32];
			snprintf(seg_name, sizeof(seg_name), "ipa_fws.b%02u", elf.file_seg_idx[i]);
			if (annibale_fw_exists(seg_name)) {
				segs_found++;
			}
		}
		if (segs_found != check_n) {
			mdt_ok = false;
		}
	}
	if (mdt_alloc != 0u && mdt_buf != NULL) {
		kfree_data(mdt_buf, mdt_alloc);
	}

	bool probe_ok = memmap_ok && ip0_vote != 0u && mc0_peak != 0u && smmu_ok && mdt_ok;
	lck_mtx_lock(&ipa_bringup_lock);
	waffle_ipa_state.probe_done     = true;
	waffle_ipa_state.probe_ok       = probe_ok;
	waffle_ipa_state.memmap_ok      = memmap_ok;
	waffle_ipa_state.lowdma_ok      = lowdma_ok;
	waffle_ipa_state.lowdma_pa      = gsi_pa;
	waffle_ipa_state.ip0_addr       = ip0_addr;
	waffle_ipa_state.ip0_vote       = ip0_vote;
	waffle_ipa_state.mc0_peak       = mc0_peak;
	waffle_ipa_state.smmu_probe_ok  = smmu_ok;
	waffle_ipa_state.smmu_ap_slot   = ap_m.slot;
	waffle_ipa_state.smmu_ap_bank   = ap_m.bank;
	waffle_ipa_state.smmu_uc_slot   = uc_m.slot;
	waffle_ipa_state.smmu_uc_bank   = uc_m.bank;
	waffle_ipa_state.pas15_rc       = pas_rc;
	waffle_ipa_state.pas15_sup      = pas_sup;
	waffle_ipa_state.mdt_ok         = mdt_ok;
	waffle_ipa_state.mdt_segs       = elf.file_segs;
	waffle_ipa_state.mdt_segs_found = segs_found;
	waffle_ipa_state.mdt_sz         = mdt_sz;
	waffle_ipa_state.mdt_span       = elf.image_span;
	lck_mtx_unlock(&ipa_bringup_lock);

	printf("annibale-ipa: waffle probe mem=%d ipa_fw=%#llx/%#llx ipa_gsi=%#llx/%#llx "
	    "sram_end=%#x q6_smem=%#x lowdma=%d(%#llx)\n",
	    memmap_ok ? 1 : 0,
	    (unsigned long long)WAFFLE_IPA_FW_REGION_PHYS, (unsigned long long)WAFFLE_IPA_FW_REGION_SIZE,
	    (unsigned long long)WAFFLE_IPA_GSI_REGION_PHYS, (unsigned long long)WAFFLE_IPA_GSI_REGION_SIZE,
	    ipa_mem_part_waffle.end_ofst, ipa_mem_part_waffle.q6_smem_size,
	    lowdma_ok ? 1 : 0, (unsigned long long)gsi_pa);
	printf("annibale-ipa: waffle probe IP0=%#x(vote=%u) MC0_svs2=%u SMMU=%d(ap=%u/%u uc=%u/%u) "
	    "PAS15_sup=(%lld,%#llx) mdt=%d(sz=%llu ph=%u segs=%u/%u span=%#llx)\n",
	    ip0_addr, ip0_vote, mc0_peak, smmu_ok ? 1 : 0,
	    ap_m.slot, ap_m.bank, uc_m.slot, uc_m.bank,
	    (long long)pas_rc, (unsigned long long)pas_sup,
	    mdt_ok ? 1 : 0, (unsigned long long)mdt_sz, elf.phnum,
	    segs_found, elf.file_segs, (unsigned long long)elf.image_span);
	printf("annibale-ipa: waffle stage-1 read-only probe complete: ok=%d return_safe=%d "
	    "(IPA/GSI MMIO version read requires IP0+CN0 clocks via waffle_ipa=2 ipa_stage=14)\n",
	    probe_ok ? 1 : 0, annibale_ipa_return_safe() ? 1 : 0);
}

static void
waffle_ipa_probe_thread(__unused void *arg, __unused wait_result_t wres)
{
	for (unsigned w = 0; w < 50u; w++) {
		if (annibale_fw_exists("ipa_fws.mdt")) {
			break;
		}
		delay_for_interval(100, NSEC_PER_MSEC);
	}
	waffle_ipa_probe_stage1();
	thread_terminate(current_thread());
}

static int
annibale_waffle_ipa_status_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	char text[384];

	lck_mtx_lock(&ipa_bringup_lock);
	int len = snprintf(text, sizeof(text),
	    "mode=%u probe=%d/%d mem=%d lowdma=%d(%#llx) ip0=%#x/%u mc0=%u smmu=%d(%u/%u,%u/%u) "
	    "pas15=%lld/%#llx mdt=%d(%u/%u,%#llx) stage=%d ready=%d safe=%d "
	    "irq=%d(intid=%u hard=%llu spur=%llu unarm=%llu storm=%d)",
	    (unsigned)waffle_ipa_state.mode,
	    waffle_ipa_state.probe_done ? 1 : 0, waffle_ipa_state.probe_ok ? 1 : 0,
	    waffle_ipa_state.memmap_ok ? 1 : 0, waffle_ipa_state.lowdma_ok ? 1 : 0,
	    (unsigned long long)waffle_ipa_state.lowdma_pa,
	    waffle_ipa_state.ip0_addr, waffle_ipa_state.ip0_vote, waffle_ipa_state.mc0_peak,
	    waffle_ipa_state.smmu_probe_ok ? 1 : 0,
	    waffle_ipa_state.smmu_ap_slot, waffle_ipa_state.smmu_ap_bank,
	    waffle_ipa_state.smmu_uc_slot, waffle_ipa_state.smmu_uc_bank,
	    (long long)waffle_ipa_state.pas15_rc, (unsigned long long)waffle_ipa_state.pas15_sup,
	    waffle_ipa_state.mdt_ok ? 1 : 0,
	    waffle_ipa_state.mdt_segs_found, waffle_ipa_state.mdt_segs,
	    (unsigned long long)waffle_ipa_state.mdt_span,
	    (int)ipa_bringup_state.stage,
	    __atomic_load_n(&ipa_data_is_ready, __ATOMIC_ACQUIRE) ? 1 : 0,
	    annibale_ipa_return_safe() ? 1 : 0,
	    waffle_ipa_irq_active() ? 1 : 0,
	    WAFFLE_GSI_IRQ_INTID,
	    (unsigned long long)__atomic_load_n(&waffle_ipa_irq.hard_cnt, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&waffle_ipa_irq.spurious_cnt, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&waffle_ipa_irq.unarmed_cnt, __ATOMIC_RELAXED),
	    __atomic_load_n(&waffle_ipa_irq.storm_fallback, __ATOMIC_ACQUIRE) ? 1 : 0);
	lck_mtx_unlock(&ipa_bringup_lock);
	if (len < 0) {
		return EIO;
	}
	size_t out_len = (size_t)len + 1u < sizeof(text) ? (size_t)len + 1u : sizeof(text);
	return SYSCTL_OUT(req, text, out_len);
}

static int
annibale_waffle_ipa_irq_stats_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	unsigned gic_en = 0, gic_pend = 0;
	char route[192], text[512];
	bool has_state = gic_v3_spi_state(WAFFLE_GSI_IRQ_INTID, &gic_en, &gic_pend);
	if (!has_state || gic_v3_spi_route_report(WAFFLE_GSI_IRQ_INTID, "gsi", route, sizeof(route)) < 0) {
		snprintf(route, sizeof(route), "route=unavail");
	}
	int len = snprintf(text, sizeof(text),
	    "irq_active=%d cfg=%d attached=%d hw=%d intid=%u mod=%u/%u "
	    "hard=%llu gic_cnt=%llu wake=%llu drain=%llu spurious=%llu unarmed=%llu "
	    "inline_reclaim=%llu storm_fallback=%d gic_en=%u gic_pend=%u %s",
	    waffle_ipa_irq_active() ? 1 : 0,
	    waffle_ipa_irq.cfg_enabled ? 1 : 0,
	    __atomic_load_n(&waffle_ipa_irq.attached, __ATOMIC_ACQUIRE) ? 1 : 0,
	    __atomic_load_n(&waffle_ipa_irq.hw_enabled, __ATOMIC_ACQUIRE) ? 1 : 0,
	    WAFFLE_GSI_IRQ_INTID,
	    (unsigned)waffle_ipa_irq.modt, (unsigned)waffle_ipa_irq.modc,
	    (unsigned long long)__atomic_load_n(&waffle_ipa_irq.hard_cnt, __ATOMIC_RELAXED),
	    (unsigned long long)gic_v3_spi_count(WAFFLE_GSI_IRQ_INTID),
	    (unsigned long long)__atomic_load_n(&waffle_ipa_irq.wake_cnt, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&waffle_ipa_irq.drain_rounds, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&waffle_ipa_irq.spurious_cnt, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&waffle_ipa_irq.unarmed_cnt, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&waffle_ipa_irq.inline_reclaim_gen, __ATOMIC_RELAXED),
	    __atomic_load_n(&waffle_ipa_irq.storm_fallback, __ATOMIC_ACQUIRE) ? 1 : 0,
	    has_state ? gic_en : 0u,
	    has_state ? gic_pend : 0u,
	    route);
	if (len < 0) {
		return EIO;
	}
	size_t out_len = (size_t)len + 1u < sizeof(text) ? (size_t)len + 1u : sizeof(text);
	return SYSCTL_OUT(req, text, out_len);
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, waffle_ipa_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, annibale_waffle_ipa_status_sysctl, "A", "OnePlus 12 (waffle) SM8650 IPA probe/bring-up status");
SYSCTL_PROC(_kern_annibale, OID_AUTO, waffle_ipa_irq_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, annibale_waffle_ipa_irq_stats_sysctl, "A", "OnePlus 12 (waffle) SM8650 IPA GSI IRQ telemetry");

static void
waffle_ipa_power_release(void)
{
	if (!waffle_ipa_state.warm_return_enabled ||
	    !__atomic_load_n(&ipa_power_started, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&ipa_gsi_dma_active, __ATOMIC_ACQUIRE)) {
		return;
	}
	bool ip0_off = annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_MODEM, "IP0", 0, 0, false);
	static const char *const icc_bcms[] = { "CN0", "SN0", "SH1", "SH0", "MC0" };
	for (unsigned i = 0; i < (unsigned)(sizeof(icc_bcms) / sizeof(icc_bcms[0])); i++) {
		(void)annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_MODEM, icc_bcms[i], 0, 0, false);
	}
	if (ip0_off && !__atomic_load_n(&ipa_gsi_dma_active, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&ipa_power_started, false, __ATOMIC_RELEASE);
		printf("annibale-ipa: waffle warm return teardown ok (GSI stopped, IP0/BCM votes dropped)\n");
	} else {
		printf("annibale-ipa: waffle warm return teardown incomplete (ip0_off=%d); retaining hold\n",
		    ip0_off ? 1 : 0);
	}
}

bool annibale_ipa_return_quiesce(void);

bool
annibale_ipa_return_quiesce(void)
{
	if (annibale_platform_is_waffle()) {
		__atomic_store_n(&waffle_ipa_irq.stopping, true, __ATOMIC_RELEASE);
		__atomic_store_n(&waffle_ipa_irq.enabled, false, __ATOMIC_RELEASE);
		__atomic_store_n(&waffle_ipa_irq.state, WAFFLE_IPA_IRQ_DISARMED, __ATOMIC_RELEASE);
		gic_v3_spi_mask(WAFFLE_GSI_IRQ_INTID);
		if (ipa_gsi_vbase != 0 &&
		    __atomic_load_n(&ipa_power_started, __ATOMIC_ACQUIRE) &&
		    __atomic_load_n(&waffle_ipa_irq.hw_enabled, __ATOMIC_ACQUIRE)) {
			ipa_gsi_wr(GSI_REG_CNTXT_TYPE_IRQ_MSK, 0u);
			ipa_gsi_wr(GSI_REG_SRC_IEOB_IRQ_MSK, 0u);
			ipa_gsi_wr(GSI_REG_SRC_IEOB_IRQ_CLR, 0xffffffffu);
			__atomic_store_n(&waffle_ipa_irq.hw_enabled, false, __ATOMIC_RELEASE);
		}
	}
	return annibale_ipa_return_safe();
}

static void
waffle_ipa_init(void)
{
	uint32_t raw_mode = 0, ipa_hold_arg = 0, ipa_stage_arg = 0, mpss_diag = 0, warm_ret = 1u;
	uint32_t irq_arg = 1u, modt_arg = WAFFLE_IPA_IRQ_DEFAULT_MODT, modc_arg = WAFFLE_IPA_IRQ_DEFAULT_MODC;
	bool has_arg = PE_parse_boot_argn("waffle_ipa", &raw_mode, sizeof(raw_mode));
	enum waffle_ipa_mode mode = waffle_ipa_parse_mode(has_arg, raw_mode);

	waffle_ipa_state.mode = mode;
	waffle_ipa_state.warm_return_enabled =
	    !(PE_parse_boot_argn("waffle_ipa_warm_return", &warm_ret, sizeof(warm_ret)) && warm_ret == 0u);
	waffle_ipa_irq.cfg_enabled =
	    !(PE_parse_boot_argn("waffle_ipa_irq", &irq_arg, sizeof(irq_arg)) && irq_arg == 0u);
	waffle_ipa_irq.modt =
	    PE_parse_boot_argn("waffle_ipa_modt", &modt_arg, sizeof(modt_arg)) ?
	    (uint16_t)(modt_arg > 0xffffu ? 0xffffu : modt_arg) : WAFFLE_IPA_IRQ_DEFAULT_MODT;
	waffle_ipa_irq.modc =
	    PE_parse_boot_argn("waffle_ipa_modc", &modc_arg, sizeof(modc_arg)) ?
	    (uint8_t)(modc_arg > 0xffu ? 0xffu : modc_arg) : WAFFLE_IPA_IRQ_DEFAULT_MODC;
	if (mode == WAFFLE_IPA_MODE_OFF) {
		printf("annibale-ipa: waffle SM8650 IPA disabled (pass waffle_ipa=1 probe or waffle_ipa=2 full)\n");
		return;
	}
	if (mode == WAFFLE_IPA_MODE_PROBE) {
		thread_t th = THREAD_NULL;
		printf("annibale-ipa: waffle SM8650 IPA stage-1 read-only probe starting\n");
		if (kernel_thread_start(waffle_ipa_probe_thread, NULL, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
		}
		return;
	}

	/* Stage 2 (waffle_ipa=2): full SM8650 IPA v5.5 data plane + pdp_ip0..3 interfaces. */
	if (!waffle_ipa_check_memmap()) {
		printf("annibale-ipa: waffle stage-2 aborted: SM8650 memory/SRAM invariants failed\n");
		return;
	}
	ipa_attach_pdp_ifnets();
	ipa_data_requested = true;
	ipa_hold_active = PE_parse_boot_argn("ipa_hold", &ipa_hold_arg, sizeof(ipa_hold_arg)) &&
	    ipa_hold_arg == 1u;
	if (PE_parse_boot_argn("ipa_stage", &ipa_stage_arg, sizeof(ipa_stage_arg)) &&
	    ipa_stage_arg <= 255u && ipa_stage_cap_rank((uint8_t)ipa_stage_arg) != 0u) {
		ipa_bringup_state.max_stage = (uint8_t)ipa_stage_arg;
	}
	if (PE_parse_boot_argn("mpss_diag", &mpss_diag, sizeof(mpss_diag)) && mpss_diag == 1u) {
		ipa_diag_requested = true;
	}

	struct ipa_bringup_preflight p;
	uint32_t dl_agg_kb = 6u;
	if (PE_parse_boot_argn("waffle_ipa_dl_agg_kb", &dl_agg_kb, sizeof(dl_agg_kb))) {
		if (dl_agg_kb > 6u) {
			dl_agg_kb = 6u;
		}
	}
	ipa_wan_dl_agg_kb = (uint8_t)dl_agg_kb;
	ipa_wan_dl_agg_pkts = 0u;
	annibale_ipa_ep_register_default();
	ipa_data_preflight(&p);
	printf("annibale-ipa: waffle stage-2 armed (sram_end=%#x fnr=52 q6_smem=%#x hold=%u cap=%u "
	    "ip0=%u smmu=%u ep=%u irq=%u mod=%u/%u dl_agg=%uKB; driven by waffle_modem=2)\n",
	    ipa_mem_part_waffle.end_ofst, ipa_mem_part_waffle.q6_smem_size,
	    ipa_hold_active ? 1u : 0u, ipa_bringup_state.max_stage,
	    p.ip0_quantize_ok ? 1u : 0u, p.smmu_sid_owned ? 1u : 0u,
	    ipa_data_ep_validate() == 0 ? 1u : 0u,
	    waffle_ipa_irq.cfg_enabled ? 1u : 0u,
	    (unsigned)waffle_ipa_irq.modt, (unsigned)waffle_ipa_irq.modc,
	    (unsigned)ipa_wan_dl_agg_kb);
}

#endif /* KERNEL */

#endif /* _ANNIBALE_WAFFLE_IPA_INC_ */
