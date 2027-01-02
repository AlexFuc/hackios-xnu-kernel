#ifndef _ANNIBALE_IPA_DATA_INC_
#define _ANNIBALE_IPA_DATA_INC_
#include "annibale_apps_smmu_private.h"

/*
 * Device wiring for the IPA 5.5 / GSI 5.5 WAN data plane: runtime preflight, AP SID 0x4a0 SMMU S1
 * bypass, PAS 15 ipa_fws authentication, IPA 0x03f40000 SRAM & APPS_CMD_PROD table initialization,
 * Q6 SMEM item 497 allocation, DPM Open Port, IPA QMI 0x31 handshake, WAN endpoint setup, and
 * unified GSI stop/drain with DMA memory retention on unconfirmed stop.
 */

#define IPA_GSI_REG_SIZE        0x000fc000ULL
#define IPA_GSI_RING_MEM_SIZE   0x00020000u     /* shared event ring + TX/RX/CMD rings + pools */
#define IPA_GSI_EVT_RING_LEN    0x00001000u
#define IPA_GSI_XFER_RING_LEN   0x00004000u
#define IPA_GSI_WAN_EVT_RING    0u              /* first free AP ring; MHI rings 9..11 avoided */
#define IPA_GSI_RX_RING_OFF     0x0000u
#define IPA_GSI_TX_RING_OFF     IPA_GSI_XFER_RING_LEN
#define IPA_GSI_EVT_RING_OFF    (2u * IPA_GSI_XFER_RING_LEN)
#define IPA_GSI_RX_POOL_OFF     0x9000u
#define IPA_GSI_TX_POOL_OFF     0x10000u
#define IPA_RX_BUF_COUNT        8u
#define IPA_RX_BUF_CAP          (IPA_FRAME_MAX + IPA_WAN_STATUS_55_LEN)
#define IPA_RX_BUF_STRIDE       0x840u          /* 2112: 64-byte aligned, >= IPA_RX_BUF_CAP */
#define IPA_TX_BUF_COUNT        16u
#define IPA_TX_BUF_CAP          (IPA_FRAME_MAX + QMAP_HDR_LEN + 4u)
#define IPA_TX_BUF_STRIDE       0x840u
/* OnePlus 12 (waffle) 512 KiB GSI arena (512-slot event ring + 128 TX + fallback 64 RX) +
 * dedicated 768 KiB lowdma RX pool (92 x 8448 B buffers for 8 KiB QMAP DL aggregates + headroom). */
#define IPA_WAFFLE_GSI_RING_MEM_SIZE 0x00080000u
#define IPA_WAFFLE_GSI_EVT_RING_LEN  0x00002000u /* 512 completion events (>= 92 RX + 128 TX) */
#define IPA_WAFFLE_RX_POOL_OFF  0x10000u
#define IPA_WAFFLE_RX_BUF_COUNT 64u
#define IPA_WAFFLE_TX_POOL_OFF  0x38000u
#define IPA_WAFFLE_TX_BUF_COUNT 128u
#define IPA_WAFFLE_WDA_DL_MAX   8192u            /* WDA TLV 0x16 dl_max_size advertised to MPSS */
#define IPA_WAFFLE_RX_FRAME_MAX 8384u            /* 8 KiB QMAP DL aggregate + 192 B header/pad headroom */
#define IPA_WAFFLE_RX_BUF_CAP   (IPA_WAFFLE_RX_FRAME_MAX + IPA_WAN_STATUS_55_LEN)
#define IPA_WAFFLE_RX_BUF_STRIDE 0x2100u         /* 8448 B: 64-byte aligned, >= IPA_WAFFLE_RX_BUF_CAP */
#define IPA_WAFFLE_RX_POOL_MEM_SIZE 0x000c0000u  /* 768 KiB dedicated <4 GiB lowdma RX pool */
#define IPA_WAFFLE_RX_BIG_BUF_COUNT 92u          /* 92 * 8448 = 777,216 B <= 786,432 B */
/* Temporary APPS_CMD_PROD ring and table-image scratch inside the unused 0xd200..0xffff gap. */
#define IPA_GSI_CMD_RING_OFF    0xd400u
#define IPA_GSI_CMD_RING_LEN    0x0100u
#define IPA_GSI_CMD_PYLD_OFF    0xd500u
#define IPA_GSI_CMD_PYLD_CAP    0x0100u
#define IPA_GSI_CMD_IMG_OFF     0xd600u
#define IPA_GSI_CMD_IMG_CAP     0x2800u
#define IPA_SMEM_PHYS_PRIMARY   0x81d00000ULL
#define IPA_SMEM_SIZE           0x00200000ULL
#define IPA_TCSR_MUTEX3_PHYS    0x01f43000ULL
#define IPA_SMEM_HOST_APPS      0u
#define IPA_SMEM_HOST_MPSS      1u
#define IPA_SMEM_CANARY         0xa5a5u
#define IPA_SMEM_HWLOCK_APPS    1u

_Static_assert(IPA_GSI_EVT_RING_OFF + IPA_GSI_EVT_RING_LEN <= IPA_GSI_RX_POOL_OFF, "event ring overlaps RX");
_Static_assert(IPA_GSI_RX_POOL_OFF + IPA_RX_BUF_COUNT * IPA_RX_BUF_STRIDE <= IPA_GSI_CMD_RING_OFF, "RX overlaps CMD");
_Static_assert(IPA_GSI_CMD_IMG_OFF + IPA_GSI_CMD_IMG_CAP <= IPA_GSI_TX_POOL_OFF, "CMD scratch overlaps TX");
_Static_assert(IPA_GSI_TX_POOL_OFF + IPA_TX_BUF_COUNT * IPA_TX_BUF_STRIDE <= IPA_GSI_RING_MEM_SIZE, "TX exceeds allocation");
_Static_assert(IPA_GSI_EVT_RING_OFF + IPA_WAFFLE_GSI_EVT_RING_LEN <= IPA_GSI_CMD_RING_OFF, "waffle event ring overlaps CMD");
_Static_assert(IPA_GSI_CMD_IMG_OFF + IPA_GSI_CMD_IMG_CAP <= IPA_WAFFLE_RX_POOL_OFF, "waffle CMD overlaps RX");
_Static_assert(IPA_WAFFLE_RX_POOL_OFF + IPA_WAFFLE_RX_BUF_COUNT * IPA_RX_BUF_STRIDE <= IPA_WAFFLE_TX_POOL_OFF, "waffle RX overlaps TX");
_Static_assert(IPA_WAFFLE_TX_POOL_OFF + IPA_WAFFLE_TX_BUF_COUNT * IPA_TX_BUF_STRIDE <= IPA_WAFFLE_GSI_RING_MEM_SIZE, "waffle TX exceeds allocation");
_Static_assert(IPA_WAFFLE_RX_BIG_BUF_COUNT * IPA_WAFFLE_RX_BUF_STRIDE + IPA_WAFFLE_RX_FRAME_MAX <= IPA_WAFFLE_RX_POOL_MEM_SIZE, "waffle big RX + reasm exceeds pool");
_Static_assert(IPA_WAFFLE_RX_BIG_BUF_COUNT >= IPA_WAFFLE_RX_BUF_COUNT, "waffle big RX count < fallback");

extern lck_mtx_t annibale_smem_alloc_lock;
extern void annibale_qrtr_fresh(void);
extern int annibale_qrtr_publish(struct annibale_qrtr_port *port, uint32_t service,
    uint32_t version, uint32_t instance);
extern void annibale_modem_smp2p_set_ipa_clk(bool valid, bool enabled);
#ifdef KERNEL
static int waffle_ipa_power_acquire(void);
static void waffle_ipa_power_release(void);
static void waffle_ipa_init(void);
static void waffle_ipa_irq_start(void);
static void waffle_ipa_irq_stop(void);
static bool waffle_ipa_irq_active(void);
static void waffle_ipa_note_inline_reclaim(void);
static void waffle_ipa_irq_mod_cfg(uint16_t *modt_out, uint8_t *modc_out);
#endif

static LCK_MTX_DECLARE(ipa_bringup_lock, &ipa_lck_grp);
static LCK_MTX_DECLARE(ipa_evt_lock, &ipa_lck_grp);
static struct ipa_bringup ipa_bringup_state;
static struct ipa_sram_info ipa_sram_cfg;
static bool ipa_data_requested, ipa_hold_active, ipa_pas15_authed, ipa_gsi_ring_from_lowdma;
static bool ipa_gsi_rx_pool_from_lowdma;
static bool ipa_diag_requested, ipa_diag_opened;
static bool ipa_data_is_ready;
static uint32_t ipa_ssr_generation, ipa_per_stats_smem_pa, ipa_gsi_hw_info;
static unsigned ipa_smmu_last_slot, ipa_smmu_last_bank, ipa_smmu_uc_slot, ipa_smmu_uc_bank;
static vm_offset_t ipa_reg_vbase, ipa_gsi_ring_va, ipa_gsi_rx_pool_va, ipa_smem_vbase, ipa_tcsr_mutex3_vbase;
static struct annibale_qrtr_port *ipa_diag_port;
static uint64_t ipa_gsi_ring_pa, ipa_gsi_rx_pool_pa;
static uint32_t ipa_gsi_ring_size, ipa_gsi_rx_pool_size;
static uint64_t ipa_last_activity_abs;
/* WAN receive framing state and the GSI receive/transmit rings (storage lives in the contiguous region). */
static struct ipa_wan_rx ipa_wan_rx;
static uint8_t ipa_wan_rx_frame[IPA_FRAME_MAX];
static struct ipa_rx_ring ipa_rx_ring;
static uint16_t ipa_rx_slot_buf[IPA_GSI_XFER_RING_LEN / IPA_RX_ELEM];
static bool ipa_rx_buf_busy[IPA_WAFFLE_RX_BIG_BUF_COUNT];
static struct ipa_tx_ring ipa_tx_ring;
static uint16_t ipa_tx_slot_buf[IPA_GSI_XFER_RING_LEN / IPA_TX_ELEM];
static bool ipa_tx_buf_busy[IPA_WAFFLE_TX_BUF_COUNT];
/* Loader return can run after the other CPUs stop, including during power-up or a panic. */
static bool ipa_power_started;
static bool ipa_gsi_dma_active;

bool
annibale_ipa_return_safe(void)
{
	/* Stopping TX submissions does not stop the GSI DMA engines. Retain memory until reset. */
	return !__atomic_load_n(&ipa_power_started, __ATOMIC_ACQUIRE) &&
	       !__atomic_load_n(&ipa_gsi_dma_active, __ATOMIC_ACQUIRE);
}

static int
ipa_data_power_acquire(void)
{
#ifdef KERNEL
	if (annibale_platform_is_waffle()) {
		return waffle_ipa_power_acquire();
	}
#endif
	const uint8_t *aux = NULL;
	uint32_t len = 0;
	uint32_t addr = annibale_cmd_db_lookup("IP0", &aux, &len);
	uint32_t vote = ipa_ip0_vote(addr, aux, len);
	if (!vote) {
		return EINVAL;
	}
	__atomic_store_n(&ipa_power_started, true, __ATOMIC_RELEASE);
#ifdef KERNEL
	printf("annibale-ipa: step POWER starting (IP0 addr=%#x vote=%u)\n", addr, vote);
#endif
	if (annibale_rpmh_ipa_icc_active(true) != ANNIBALE_RPMH_IPA_ICC_COMPLETED) {
		return EIO;
	}
	/* SM8750 clk-rpmh: IP0 uses a separate active-only BCM command with X=0 and Y=rate/unit. */
	if (!annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_MODEM, "IP0", 0, vote, false)) {
		printf("annibale-ipa: IP0 clock request not confirmed; retaining ICC vote\n");
		return EIO;
	}
#ifdef KERNEL
	delay_for_interval(1, NSEC_PER_MSEC);
	printf("annibale-ipa: step POWER ok\n");
#endif
	return 0;
}

/*
 * AP SID 0x4a0 S1 bypass. Selection and programming run under the shared apps_smmu route mutex and
 * skip camera-retained banks. Preflight runs a read-only probe under the same lock before power.
 */
static const struct ipa_smmu_ops *ipa_smmu_ops;
static void
annibale_ipa_smmu_set_ops(const struct ipa_smmu_ops *ops)
{
	ipa_smmu_ops = ops;
}

static int
ipa_data_smmu_map(void)
{
	struct ipa_smmu_map m, m_uc;
	if (ipa_smmu_ops == NULL) {
		return EIO;
	}
#ifdef KERNEL
	printf("annibale-ipa: step SMMU starting (ap=%#x uc=%#x)\n", IPA_SMMU_AP_SID, IPA_SMMU_UC_SID);
#endif
	int rc = ipa_smmu_map_pair(ipa_smmu_ops, IPA_SMMU_AP_SID, IPA_SMMU_UC_SID, &m, &m_uc);
	if (rc == 0) {
#ifdef KERNEL
		ipa_smmu_last_slot = m.slot;
		ipa_smmu_last_bank = m.bank;
		ipa_smmu_uc_slot = m_uc.slot;
		ipa_smmu_uc_bank = m_uc.bank;
#endif
		printf("annibale-ipa: SMMU S1 bypass ap=%#x(%u/%u m=%d) uc=%#x(%u/%u m=%d)\n",
		    IPA_SMMU_AP_SID, m.slot, m.bank, m.already_matched,
		    IPA_SMMU_UC_SID, m_uc.slot, m_uc.bank, m_uc.already_matched);
	}
	return rc;
}

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
static vm_offset_t ipa_smmu_vbase;
static uint32_t
ipa_smmu_rd(uint32_t off)
{
#if defined(__aarch64__) && defined(KERNEL)
	/* QHEE/Gunyah Stage-2 MMIO traps fault on post-index/writeback forms (ESR_EL2.ISV=0). */
	uint32_t val;
	__asm__ volatile("ldr %w0, [%1]" : "=r"(val) : "r"(ipa_smmu_vbase + off) : "memory");
	__builtin_arm_dsb(0xf);
	return val;
#else
	return *(volatile uint32_t *)(ipa_smmu_vbase + off);
#endif
}

static void
ipa_smmu_wr(uint32_t off, uint32_t val)
{
#if defined(__aarch64__) && defined(KERNEL)
	__builtin_arm_dsb(0xf);
	__asm__ volatile("str %w0, [%1]" : : "r"(val), "r"(ipa_smmu_vbase + off) : "memory");
	__builtin_arm_dsb(0xf);
#else
	*(volatile uint32_t *)(ipa_smmu_vbase + off) = val;
	__builtin_arm_dsb(0xf);
#endif
}

static void
annibale_ipa_smmu_register(void)
{
	if (ipa_smmu_vbase == 0) {
		ipa_smmu_vbase = ml_io_map(IPA_SMMU_PHYS, IPA_SMMU_SIZE);
	}
	if (ipa_smmu_vbase == 0) {
		return;
	}
	static const struct ipa_smmu_ops ops = {
		.lock = annibale_apps_smmu_lock,
		.unlock = annibale_apps_smmu_unlock,
		.bank_retained = annibale_camera_smmu_bank_retained,
		.rd = ipa_smmu_rd,
		.wr = ipa_smmu_wr,
	};
	annibale_ipa_smmu_set_ops(&ops);
}

static uint32_t
ipa_reg_rd(uint32_t off)
{
	if (ipa_reg_vbase == 0 || off + 4u > IPA_REG_SIZE) {
		return 0u;
	}
	uint32_t v = *(volatile uint32_t *)(ipa_reg_vbase + off);
	__builtin_arm_dsb(0xf);
	return v;
}

static void
ipa_reg_wr(uint32_t off, uint32_t val)
{
	if (ipa_reg_vbase == 0 || off + 4u > IPA_REG_SIZE) {
		return;
	}
	__builtin_arm_dsb(0xf);
	*(volatile uint32_t *)(ipa_reg_vbase + off) = val;
	__builtin_arm_dsb(0xf);
}

static const struct ipa_ep_ops ipa_device_ep_ops = {
	.rd = ipa_reg_rd,
	.wr = ipa_reg_wr,
};

/*
 * IPA endpoint init integration point. Both WAN pipes (APPS_WAN_PROD ep 2 and APPS_WAN_CONS ep 24)
 * must be configured and enabled before the data path can reach READY.
 */
#define IPA_EP_WAN_CFG_MAX 4u
static const struct ipa_ep_ops *ipa_ep_ops;
static struct ipa_ep_cfg ipa_ep_wan_cfg[IPA_EP_WAN_CFG_MAX];
static unsigned ipa_ep_wan_cfg_n;

void annibale_ipa_ep_set_ops(const struct ipa_ep_ops *ops, const struct ipa_ep_cfg *cfgs, unsigned n);

void
annibale_ipa_ep_set_ops(const struct ipa_ep_ops *ops, const struct ipa_ep_cfg *cfgs, unsigned n)
{
	ipa_ep_ops = ops;
	ipa_ep_wan_cfg_n = 0;
	if (ops == NULL || cfgs == NULL || n > IPA_EP_WAN_CFG_MAX) {
		return;
	}
	for (unsigned i = 0; i < n; i++) {
		ipa_ep_wan_cfg[i] = cfgs[i];
		ipa_ep_wan_cfg_n++;
	}
}

static int
ipa_data_ep_validate(void)
{
	uint32_t configured = 0, enabled = 0;
	const uint32_t wan = (1u << IPA_EP_WAN_TX) | (1u << IPA_EP_WAN_RX);
	if (ipa_ep_ops == NULL || ipa_ep_ops->wr == NULL) {
		return ENOTSUP;
	}
	for (unsigned i = 0; i < ipa_ep_wan_cfg_n; i++) {
		const struct ipa_ep_cfg *cfg = &ipa_ep_wan_cfg[i];
		if (cfg->ep >= IPA_EP_MAX) {
			return EINVAL;
		}
		uint32_t bit = 1u << cfg->ep;
		if (configured & bit) {
			return EINVAL;
		}
		configured |= bit;
		if (cfg->enable) {
			enabled |= bit;
		}
	}
	return (enabled & wan) == wan ? 0 : ENOTSUP;
}

static int
ipa_data_ep_setup(void)
{
	int rc = ipa_data_ep_validate();
	if (rc != 0) {
		return rc;
	}
	printf("annibale-ipa: step ENDPOINTS starting (n=%u)\n", ipa_ep_wan_cfg_n);
	for (unsigned i = 0; i < ipa_ep_wan_cfg_n; i++) {
		rc = ipa_ep_apply(ipa_ep_ops, &ipa_ep_wan_cfg[i]);
		if (rc != 0) {
			printf("annibale-ipa: endpoint %u init failed rc=%d\n",
			    ipa_ep_wan_cfg[i].ep, rc);
			return rc;
		}
	}
	printf("annibale-ipa: step ENDPOINTS ok\n");
	return 0;
}

static int
ipa_data_pas_load(void)
{
	uint32_t initialized = 0;
	uint64_t res1 = 0;
	bool terminal = false;
	if (ipa_pas15_authed) {
		return 0;
	}
	printf("annibale-ipa: step PAS15 starting (phys=%#llx sz=%#llx)\n",
	    (unsigned long long)IPA_GSI_MEM_PHYS, (unsigned long long)IPA_GSI_MEM_SIZE);
	if (!annibale_load_mdt_image("ipa_fws", IPA_PAS_ID, 0,
	    IPA_GSI_MEM_PHYS, IPA_GSI_MEM_SIZE, &initialized)) {
		return EIO;
	}
	int64_t auth_rc = annibale_tz_pas_auth_reset_detail(IPA_PAS_ID, &res1, &terminal);
	if (auth_rc != 0 || res1 != 0) {
		printf("annibale-ipa: PAS_AUTH_AND_RESET(ipa_fws, pas=%u) failed rc=%lld res1=%#llx\n",
		    IPA_PAS_ID, (long long)auth_rc, (unsigned long long)res1);
		return EIO;
	}
	ipa_pas15_authed = true;
	printf("annibale-ipa: PAS_AUTH_AND_RESET(ipa_fws, pas=%u) ok\n", IPA_PAS_ID);
	return 0;
}

static int
ipa_data_mmio_verify(void)
{
	uint32_t gsi_ver = 0;
	printf("annibale-ipa: step MMIO starting (ipa=%#llx gsi=%#llx)\n",
	    (unsigned long long)IPA_REG_PHYS, (unsigned long long)IPA_GSI_PHYS);
	if (ipa_reg_vbase == 0) {
		ipa_reg_vbase = ml_io_map_unmappable((vm_offset_t)IPA_REG_PHYS,
		    (vm_size_t)IPA_REG_SIZE, VM_WIMG_IO);
		if (ipa_reg_vbase == 0) {
			return EIO;
		}
	}
	if (ipa_gsi_vbase == 0) {
		ipa_gsi_vbase = ml_io_map_unmappable((vm_offset_t)IPA_GSI_PHYS,
		    (vm_size_t)IPA_GSI_REG_SIZE, VM_WIMG_IO);
		if (ipa_gsi_vbase == 0) {
			return EIO;
		}
	}
	const struct ipa_mem_part_cfg *mp = ipa_hw_mem_part(annibale_platform_is_waffle());
	int rc = ipa_hw_validate_sram_for(&ipa_device_ep_ops, mp, &ipa_sram_cfg);
	if (rc != 0) {
		printf("annibale-ipa: IPA 0x03f40000 SRAM validation failed rc=%d ver=%#x raw=%#x\n",
		    rc, ipa_reg_rd(IPA_HW_REG_VERSION), ipa_reg_rd(IPA_HW_REG_SHARED_MEM_SIZE));
		return rc;
	}
	printf("annibale-ipa: IPA_VERSION=%#x SRAM sz=%#x restr=%#x (need >=%#x)\n",
	    ipa_sram_cfg.ipa_version, ipa_sram_cfg.smem_sz, ipa_sram_cfg.smem_restr_bytes,
	    mp->end_ofst);
	rc = annibale_gsi_ee0_preflight(&gsi_ver);
	if (rc != 0) {
		printf("annibale-ipa: GSI EE0 preflight failed rc=%d status=%#x hw2=%#x hw4=%#x intset=%#x\n",
		    rc, ipa_gsi_rd(GSI_REG_STATUS), ipa_gsi_rd(GSI_REG_HW_PARAM_2),
		    ipa_gsi_rd(GSI_REG_HW_PARAM_4), ipa_gsi_rd(GSI_REG_CNTXT_INTSET));
		return rc;
	}
	ipa_gsi_hw_info = gsi_ver;
	printf("annibale-ipa: GSI EE0 ready max_ch=%u max_ev=%u status=%#x\n",
	    gsi_ver & 0xffffu, gsi_ver >> 16, ipa_gsi_rd(GSI_REG_STATUS));
	return 0;
}

static uint8_t ipa_wan_ul_hdr_len = 4u;
static uint8_t ipa_wan_dl_hdr_len = 4u;
static bool ipa_wan_ul_deaggr = false;
static uint8_t ipa_wan_dl_agg_kb = 0u;
static uint8_t ipa_wan_dl_agg_pkts = 0u;
static void
annibale_ipa_ep_register_default(void)
{
	struct ipa_ep_cfg cfgs[2];
	if (ipa_ep_ops != NULL && ipa_ep_ops != &ipa_device_ep_ops) {
		return;
	}
	if (ipa_ep_build_wan_cfgs(cfgs, ipa_wan_ul_hdr_len, ipa_wan_dl_hdr_len,
	    ipa_wan_ul_deaggr, ipa_wan_dl_agg_kb, ipa_wan_dl_agg_pkts) == 0) {
		annibale_ipa_ep_set_ops(&ipa_device_ep_ops, cfgs, 2u);
	}
}

int
annibale_ipa_set_wan_format(uint8_t ul_hdr_len, uint8_t dl_hdr_len,
    bool ul_deaggr, uint8_t dl_agg_byte_kb, uint8_t dl_agg_pkt_limit)
{
	struct ipa_ep_cfg cfgs[2];
	int rc = ipa_ep_build_wan_cfgs(cfgs, ul_hdr_len, dl_hdr_len,
	    ul_deaggr, dl_agg_byte_kb, dl_agg_pkt_limit);
	if (rc != 0) {
		return rc;
	}
	ipa_wan_ul_hdr_len = ul_hdr_len;
	ipa_wan_dl_hdr_len = dl_hdr_len;
	ipa_wan_ul_deaggr = ul_deaggr;
	ipa_wan_dl_agg_kb = dl_agg_byte_kb;
	ipa_wan_dl_agg_pkts = dl_agg_pkt_limit;
	const struct ipa_ep_ops *ops = ipa_ep_ops != NULL ? ipa_ep_ops : &ipa_device_ep_ops;
	annibale_ipa_ep_set_ops(ops, cfgs, 2u);
	if (__atomic_load_n(&ipa_data_is_ready, __ATOMIC_ACQUIRE) && ipa_reg_vbase != 0) {
		rc = ipa_data_ep_setup();
	}
	return rc;
}

bool
annibale_ipa_data_ready(void)
{
	return __atomic_load_n(&ipa_data_is_ready, __ATOMIC_ACQUIRE);
}

uint32_t annibale_ipa_rx_dl_max_size(void);

uint32_t
annibale_ipa_rx_dl_max_size(void)
{
	return ipa_wan_rx.capacity >= IPA_WAFFLE_WDA_DL_MAX ? IPA_WAFFLE_WDA_DL_MAX : IPA_FRAME_MAX;
}
/* WAN receive framing: a completed RX buffer is fed to the IPA 5.5 status + QMAP parser. */
static uint64_t ipa_tx_cmpl_cnt, ipa_rx_evt_cnt, ipa_rx_err_cnt;
static int
ipa_data_rx_feed(const uint8_t *data, size_t len)
{
	ipa_rx_evt_cnt++;
	int rc = ipa_wan_rx_feed(&ipa_wan_rx, data, len);
	if (rc != 0) {
		ipa_rx_err_cnt++;
	}
	return rc;
}
static void
ipa_note_activity(void)
{
#ifdef KERNEL
	__atomic_store_n(&ipa_last_activity_abs, mach_absolute_time(), __ATOMIC_RELAXED);
#endif
}

bool
annibale_ipa_busy(void)
{
	if (!__atomic_load_n(&ipa_data_is_ready, __ATOMIC_ACQUIRE)) {
		return false;
	}
#ifdef KERNEL
	if (annibale_platform_is_waffle() && waffle_ipa_irq_active()) {
		return false;
	}
	if (__atomic_load_n(&ipa_tx_ring.inflight, __ATOMIC_RELAXED) != 0u) {
		return true;
	}
	uint64_t last = __atomic_load_n(&ipa_last_activity_abs, __ATOMIC_RELAXED);
	if (last != 0u) {
		uint64_t now = mach_absolute_time(), win = 0;
		nanoseconds_to_absolutetime(100ULL * NSEC_PER_MSEC, &win);
		if (now >= last && now - last < win) {
			return true;
		}
	}
#endif
	return false;
}

/* Shared event-ring dispatch: a TX completion recycles its transport buffer. */
static void
ipa_data_tx_complete(void *ctx, uint64_t xfer_ptr)
{
	(void)ctx;
	lck_mtx_lock(&ipa_lock);
	ipa_tx_cmpl_cnt += ipa_tx_complete(&ipa_tx_ring, xfer_ptr);
	lck_mtx_unlock(&ipa_lock);
}

static const struct ipa_evt_dispatch ipa_data_dispatch = {
	IPA_GSI_WAN_TX_CH, ipa_data_tx_complete, NULL,
};

#ifdef KERNEL
static void
ipa_gsi_tx_reclaim_inline(void)
{
	bool polled_rx = false;
	if (lck_mtx_try_lock(&ipa_evt_lock)) {
		if (__atomic_load_n(&ipa_data_is_ready, __ATOMIC_ACQUIRE)) {
			struct ipa_rx_batch rx_batch = { 0 };
			uint64_t rp_before = ipa_rx_ring.evt_rp;
			ipa_rx_active_batch = &rx_batch;
			(void)ipa_gsi_evt_poll(&ipa_rx_ring, ipa_data_rx_feed, &ipa_data_dispatch);
			ipa_rx_active_batch = NULL;
			if (ipa_rx_ring.evt_rp != rp_before) {
				waffle_ipa_note_inline_reclaim();
			}
			polled_rx = ipa_rx_pending_enqueue(&rx_batch);
		}
		lck_mtx_unlock(&ipa_evt_lock);
	}
	if (polled_rx) {
		ipa_note_activity();
		ipa_rx_pending_flush(true);
	}
}

/* Direct-into-DMA mbuf TX fast path (waffle): single copy from mbuf into GSI TX buffer, zero kalloc. */
static inline void
ipa_gsi_tx_flush_db(void)
{
	lck_mtx_lock(&ipa_lock);
	ipa_tx_ring_doorbell(&ipa_tx_ring);
	lck_mtx_unlock(&ipa_lock);
}

static int
ipa_gsi_tx_submit_mbuf_opt(mbuf_t packet, size_t ip_len, uint8_t mux_id,
    bool defer_db, uint8_t dad_out[16], bool *dad_valid_out)
{
	if (dad_valid_out != NULL) {
		*dad_valid_out = false;
	}
	if (packet == NULL || ip_len < 20u || ip_len > IPA_FRAME_MAX) {
		return EMSGSIZE;
	}
	size_t pad = (4u - (ip_len & 3u)) & 3u;
	size_t qmap_total = QMAP_HDR_LEN + ip_len + pad;
	unsigned buf = 0u;
	uint8_t *dst = NULL;

	lck_mtx_lock(&ipa_lock);
	int rc = ipa_tx_reserve_buf(&ipa_tx_ring, qmap_total, &buf, &dst);
	lck_mtx_unlock(&ipa_lock);
	if (rc == EBUSY && annibale_platform_is_waffle()) {
		for (unsigned attempt = 0u; attempt < 4u && rc == EBUSY &&
		    __atomic_load_n(&ipa_data_is_ready, __ATOMIC_ACQUIRE); attempt++) {
			ipa_gsi_tx_reclaim_inline();
			lck_mtx_lock(&ipa_lock);
			rc = ipa_tx_reserve_buf(&ipa_tx_ring, qmap_total, &buf, &dst);
			lck_mtx_unlock(&ipa_lock);
			if (rc == EBUSY && attempt + 1u < 4u) {
				delay_for_interval(200u, NSEC_PER_USEC);
			}
		}
	}
	if (rc != 0) {
		return rc;
	}

	uint16_t plen = (uint16_t)(ip_len + pad);
	dst[0] = (uint8_t)(pad & 0x3fu);
	dst[1] = mux_id;
	dst[2] = (uint8_t)(plen >> 8);
	dst[3] = (uint8_t)(plen & 0xffu);
	uint8_t *ip_ptr = dst + QMAP_HDR_LEN;
	if (mbuf_copydata(packet, 0, ip_len, ip_ptr) != 0) {
		lck_mtx_lock(&ipa_lock);
		ipa_tx_abort_buf(&ipa_tx_ring, buf);
		lck_mtx_unlock(&ipa_lock);
		return EIO;
	}
	if (pad > 0u) {
		bzero(ip_ptr + ip_len, pad);
	}
	if (dad_out != NULL && dad_valid_out != NULL) {
		*dad_valid_out = ipa_extract_ipv6_dad(ip_ptr, ip_len, dad_out);
	}
	ipa_tx_clean((uintptr_t)dst, qmap_total);

	lck_mtx_lock(&ipa_lock);
	rc = defer_db ? ipa_tx_commit_buf_nodbell(&ipa_tx_ring, buf, qmap_total) :
	    ipa_tx_commit_buf(&ipa_tx_ring, buf, qmap_total);
	if (rc != 0) {
		ipa_tx_abort_buf(&ipa_tx_ring, buf);
	}
	lck_mtx_unlock(&ipa_lock);
	if (rc == 0) {
		ipa_note_activity();
	}
	return rc;
}

static inline int
ipa_gsi_tx_submit_mbuf(mbuf_t packet, size_t ip_len, uint8_t mux_id,
    uint8_t dad_out[16], bool *dad_valid_out)
{
	return ipa_gsi_tx_submit_mbuf_opt(packet, ip_len, mux_id, false, dad_out, dad_valid_out);
}
#endif

/* GSI transmit callback: copy the borrowed QMAP frame into transport DMA storage and post it. */
static int
ipa_gsi_tx_submit(const uint8_t *frame, size_t len)
{
	/* Multiple ifnets submit on the same channel; completion runs on the modem worker. */
	lck_mtx_lock(&ipa_lock);
	int rc = ipa_tx_submit(&ipa_tx_ring, frame, len);
	lck_mtx_unlock(&ipa_lock);
#ifdef KERNEL
	if (rc == EBUSY && annibale_platform_is_waffle()) {
		/* Reclaim completed TX buffers without blocking or self-deadlocking on ipa_evt_lock. */
		for (unsigned attempt = 0; attempt < 4u && rc == EBUSY &&
		    __atomic_load_n(&ipa_data_is_ready, __ATOMIC_ACQUIRE); attempt++) {
			ipa_gsi_tx_reclaim_inline();
			lck_mtx_lock(&ipa_lock);
			rc = ipa_tx_submit(&ipa_tx_ring, frame, len);
			lck_mtx_unlock(&ipa_lock);
			if (rc == EBUSY && attempt + 1u < 4u) {
				delay_for_interval(200, NSEC_PER_USEC);
			}
		}
	}
#endif
	if (rc == 0) {
		ipa_note_activity();
	}
	return rc;
}

/*
 * Unified GSI & endpoint stop sequence shared by mid-setup failure unwind and normal/SSR teardown.
 * Drains TX completions without reposting RX buffers, holds IPA endpoints, tears down all GSI
 * channels before the shared event ring, and retains DMA memory whenever hardware stop is not
 * confirmed.
 */
static void
ipa_data_gsi_teardown(bool free_ring_if_stopped)
{
	__atomic_store_n(&ipa_data_is_ready, false, __ATOMIC_RELEASE);
	annibale_ipa_set_tx_handler(NULL, 0);
#ifdef KERNEL
	if (annibale_platform_is_waffle()) {
		waffle_ipa_irq_stop();
	}
#endif
	lck_mtx_lock(&ipa_evt_lock);
	unsigned left = ipa_tx_ring.xfer_va != NULL ? ipa_tx_stop(&ipa_tx_ring) : 0u;
	bool can_drain = ipa_rx_ring.evt_va != NULL && ipa_gsi_vbase != 0;
	lck_mtx_unlock(&ipa_evt_lock);
	if (can_drain) {
		for (unsigned i = 0; i < 2000u && left != 0; i++) {
			lck_mtx_lock(&ipa_evt_lock);
			(void)ipa_gsi_evt_drain(&ipa_rx_ring, &ipa_data_dispatch);
			left = __atomic_load_n(&ipa_tx_ring.inflight, __ATOMIC_RELAXED);
			lck_mtx_unlock(&ipa_evt_lock);
			if (left != 0) {
				delay_for_interval(1, NSEC_PER_MSEC);
			}
		}
	}
	if (left != 0) {
		printf("annibale-ipa: stop left %u TX buffers in flight\n", left);
	}
	if (ipa_reg_vbase != 0) {
		ipa_ep_holb_drop(&ipa_device_ep_ops, IPA_EP_WAN_RX);
	}
	if (ipa_wan_rx_finish(&ipa_wan_rx) != 0) {
		printf("annibale-ipa: rx stop discarded a retained fragment\n");
	}
#ifdef KERNEL
	ipa_rx_pending_discard();
#endif
	bool stopped = left == 0;
	if (ipa_gsi_vbase != 0) {
		int rc_tx = annibale_gsi_channel_teardown(IPA_GSI_WAN_TX_CH);
		int rc_rx = annibale_gsi_channel_teardown(IPA_GSI_WAN_RX_CH);
		int rc_cmd = annibale_gsi_channel_teardown(IPA_GSI_CMD_TX_CH);
		int rc_ev = EBUSY;
		if (rc_tx == 0 && rc_rx == 0 && rc_cmd == 0) {
			rc_ev = annibale_gsi_evt_ring_teardown(IPA_GSI_WAN_EVT_RING);
		}
		if (rc_tx != 0 || rc_rx != 0 || rc_cmd != 0 || rc_ev != 0) {
			printf("annibale-ipa: GSI stop unconfirmed (tx=%d rx=%d cmd=%d ev=%d); retaining DMA memory\n",
			    rc_tx, rc_rx, rc_cmd, rc_ev);
			annibale_gsi_dump_diag(rc_cmd != 0 ? IPA_GSI_CMD_TX_CH :
			    (rc_tx != 0 ? IPA_GSI_WAN_TX_CH : IPA_GSI_WAN_RX_CH), IPA_GSI_WAN_EVT_RING);
			stopped = false;
		}
	} else if (__atomic_load_n(&ipa_gsi_dma_active, __ATOMIC_ACQUIRE)) {
		stopped = false;
	}
	if (ipa_reg_vbase != 0) {
		ipa_ep_hold(&ipa_device_ep_ops, IPA_EP_WAN_TX);
		ipa_ep_hold(&ipa_device_ep_ops, IPA_EP_WAN_RX);
		ipa_ep_hold(&ipa_device_ep_ops, IPA_EP_CMD_TX);
	}
	if (!stopped) {
		return;
	}
	__atomic_store_n(&ipa_gsi_dma_active, false, __ATOMIC_RELEASE);
	if (free_ring_if_stopped && ipa_gsi_ring_va != 0) {
		vm_offset_t va = ipa_gsi_ring_va;
		uint32_t rsz = ipa_gsi_ring_size != 0 ? ipa_gsi_ring_size : IPA_GSI_RING_MEM_SIZE;
		bool from_lowdma = ipa_gsi_ring_from_lowdma;
		ipa_gsi_ring_va = 0;
		ipa_gsi_ring_pa = 0;
		ipa_gsi_ring_size = 0;
		ipa_gsi_ring_from_lowdma = false;
		ipa_rx_ring = (struct ipa_rx_ring){ 0 };
		ipa_tx_ring = (struct ipa_tx_ring){ 0 };
		if (from_lowdma) {
			ml_io_unmap(va, rsz);
		} else {
			kmem_free(kernel_map, va, rsz);
		}
	}
	if (free_ring_if_stopped && ipa_gsi_rx_pool_va != 0) {
		vm_offset_t rva = ipa_gsi_rx_pool_va;
		uint32_t rpsz = ipa_gsi_rx_pool_size;
		bool rp_lowdma = ipa_gsi_rx_pool_from_lowdma;
		ipa_gsi_rx_pool_va = 0;
		ipa_gsi_rx_pool_pa = 0;
		ipa_gsi_rx_pool_size = 0;
		ipa_gsi_rx_pool_from_lowdma = false;
		if (rp_lowdma) {
			ml_io_unmap(rva, rpsz);
		} else {
			kmem_free(kernel_map, rva, rpsz);
		}
	}
}

#include "annibale_ipa_smem_cmd.inc"

static LCK_MTX_DECLARE(ipa_dpm_lock, &ipa_lck_grp);
static struct ipa_dpm_client ipa_dpm_client;
static struct annibale_qrtr_port *ipa_dpm_qrtr_port;
static uint64_t ipa_dpm_deadline;
static LCK_MTX_DECLARE(ipa_qmi_lock, &ipa_lck_grp);
static struct ipa_qmi_state ipa_qmi_ctx;
static struct annibale_qrtr_port *ipa_qmi_srv_port, *ipa_qmi_clnt_port;
static uint64_t ipa_qmi_deadline;
static void
ipa_dpm_qrtr_server(void *context, bool arrived, uint32_t service, uint32_t svc_version,
    uint32_t instance, uint32_t node, uint32_t port)
{
	(void)context; (void)svc_version; (void)instance;
	lck_mtx_lock(&ipa_dpm_lock);
	ipa_dpm_server_cb(&ipa_dpm_client, arrived, service, node, port);
	lck_mtx_unlock(&ipa_dpm_lock);
}

static void
ipa_dpm_qrtr_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	(void)context;
	lck_mtx_lock(&ipa_dpm_lock);
	ipa_dpm_rx(&ipa_dpm_client, node, port, data, length);
	lck_mtx_unlock(&ipa_dpm_lock);
}

static int
ipa_data_dpm_open(void)
{
	uint8_t buf[64];
	size_t n = 0;
	uint32_t node = 0, remote_port = 0;

	if (ipa_dpm_qrtr_port == NULL) {
		ipa_dpm_client_init(&ipa_dpm_client);
		ipa_dpm_qrtr_port = annibale_qrtr.open(ipa_dpm_qrtr_receive, ipa_dpm_qrtr_server, NULL);
		if (ipa_dpm_qrtr_port == NULL) {
			return EIO;
		}
		if (annibale_qrtr.lookup(ipa_dpm_qrtr_port, QMI_SVC_DPM, 0, 0) != 0) {
			return EIO;
		}
		annibale_qrtr_fresh();
		clock_interval_to_deadline(5, NSEC_PER_SEC, &ipa_dpm_deadline);
	}
	/* The modem worker also dispatches the response. Yield to it between transitions. */
	lck_mtx_lock(&ipa_dpm_lock);
	if (ipa_dpm_client.pending_done) {
		bool opened = ipa_dpm_client.opened;
		uint16_t res = ipa_dpm_client.pending_result, err = ipa_dpm_client.pending_error;
		lck_mtx_unlock(&ipa_dpm_lock);
		printf("annibale-ipa: DPM Open Port done opened=%d res=%u err=%u\n", opened, res, err);
		return opened ? 0 : EIO;
	}
	if (mach_absolute_time() >= ipa_dpm_deadline) {
		bool srv = ipa_dpm_client.server_present;
		uint16_t ptxn = ipa_dpm_client.pending_txn;
		lck_mtx_unlock(&ipa_dpm_lock);
		printf("annibale-ipa: DPM Open Port timed out (srv=%d pending_txn=%u)\n", srv, ptxn);
		return ETIMEDOUT;
	}
	if (!ipa_dpm_client.server_present || ipa_dpm_client.pending_txn != 0) {
		lck_mtx_unlock(&ipa_dpm_lock);
		return EINPROGRESS;
	}
	n = ipa_dpm_open_port_request(&ipa_dpm_client, buf, sizeof(buf));
	node = ipa_dpm_client.node;
	remote_port = ipa_dpm_client.remote_port;
	lck_mtx_unlock(&ipa_dpm_lock);
	if (n == 0 || annibale_qrtr.send(ipa_dpm_qrtr_port, node, remote_port, buf, n) != 0) {
		return EIO;
	}
	printf("annibale-ipa: DPM Open Port sent -> node=%u port=%u len=%zu\n", node, remote_port, n);
	clock_interval_to_deadline(5, NSEC_PER_SEC, &ipa_dpm_deadline);
	return EINPROGRESS;
}

static void
ipa_qmi_srv_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *b = (const uint8_t *)data;
	uint16_t txn = (b != NULL && length >= 7u) ? ipa_qmi_get16(b + 1u) : 0u;
	uint16_t msg = (b != NULL && length >= 7u) ? ipa_qmi_get16(b + 3u) : 0u;
	uint8_t flags = (b != NULL && length >= 1u) ? b[0] : 0xffu;

	(void)context;
	lck_mtx_lock(&ipa_qmi_lock);
	ipa_qmi_server_rx(&ipa_qmi_ctx, node, port, data, length);
	bool ind_c = ipa_qmi_ctx.ind_client_present, want = ipa_qmi_ctx.want_master_init_ind;
	bool cmplt = ipa_qmi_ctx.modem_init_cmplt;
	unsigned out_n = ipa_qmi_ctx.out_count;
	lck_mtx_unlock(&ipa_qmi_lock);
	printf("annibale-ipa: QMI 0x31 srv rx node=%u port=%u f=%#x msg=%#x txn=%u len=%zu ind=%d/%d cmplt=%d out=%u\n",
	    node, port, flags, msg, txn, length, ind_c, want, cmplt, out_n);
}

static void
ipa_qmi_clnt_server(void *context, bool arrived, uint32_t service, uint32_t svc_version,
    uint32_t instance, uint32_t node, uint32_t port)
{
	(void)context; (void)svc_version;
	lck_mtx_lock(&ipa_qmi_lock);
	ipa_qmi_modem_server_cb(&ipa_qmi_ctx, arrived, service, instance, node, port);
	bool present = ipa_qmi_ctx.modem_srv_present;
	lck_mtx_unlock(&ipa_qmi_lock);
	printf("annibale-ipa: QMI 0x31 srv cb arrived=%d svc=%#x inst=%u node=%u port=%u present=%d\n",
	    arrived, service, instance, node, port, present);
}

static void
ipa_qmi_clnt_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *b = (const uint8_t *)data;
	uint16_t txn = (b != NULL && length >= 7u) ? ipa_qmi_get16(b + 1u) : 0u;
	uint16_t msg = (b != NULL && length >= 7u) ? ipa_qmi_get16(b + 3u) : 0u;
	uint8_t flags = (b != NULL && length >= 1u) ? b[0] : 0xffu;

	(void)context;
	lck_mtx_lock(&ipa_qmi_lock);
	ipa_qmi_client_rx(&ipa_qmi_ctx, node, port, data, length);
	bool ok = ipa_qmi_ctx.init_resp_ok, fail = ipa_qmi_ctx.init_failed;
	bool pend = ipa_qmi_ctx.modem_init_pending;
	lck_mtx_unlock(&ipa_qmi_lock);
	printf("annibale-ipa: QMI 0x31 clnt rx node=%u port=%u f=%#x msg=%#x txn=%u len=%zu ok=%d fail=%d pend=%d\n",
	    node, port, flags, msg, txn, length, ok, fail, pend);
}

static int
ipa_qmi_flush_tx(void)
{
	struct ipa_qmi_out_msg msg;

	for (;;) {
		lck_mtx_lock(&ipa_qmi_lock);
		bool has = ipa_qmi_pop_out(&ipa_qmi_ctx, &msg);
		lck_mtx_unlock(&ipa_qmi_lock);
		if (!has) {
			return 0;
		}
		struct annibale_qrtr_port *p = msg.via_server ? ipa_qmi_srv_port : ipa_qmi_clnt_port;
		if (p == NULL || annibale_qrtr.send(p, msg.node, msg.port, msg.buf, msg.len) != 0) {
			return EIO;
		}
	}
}

static int
ipa_data_qmi_handshake(void)
{
	if (ipa_qmi_srv_port == NULL) {
		annibale_modem_smp2p_set_ipa_clk(true, true);
		lck_mtx_lock(&ipa_qmi_lock);
		ipa_qmi_reset(&ipa_qmi_ctx);
		ipa_qmi_ctx.master_ready = true;
		ipa_qmi_ctx.is_ssr_bootup = ipa_ssr_generation > 0u;
		lck_mtx_unlock(&ipa_qmi_lock);

		ipa_qmi_srv_port = annibale_qrtr.open(ipa_qmi_srv_receive, NULL, NULL);
		if (ipa_qmi_srv_port == NULL ||
		    annibale_qrtr_publish(ipa_qmi_srv_port, QMI_SVC_IPA,
		    QMI_IPA_SVC_VERS, QMI_IPA_AP_INSTANCE) != 0) {
			return EIO;
		}
		ipa_qmi_clnt_port = annibale_qrtr.open(ipa_qmi_clnt_receive, ipa_qmi_clnt_server, NULL);
		if (ipa_qmi_clnt_port == NULL ||
		    annibale_qrtr.lookup(ipa_qmi_clnt_port, QMI_SVC_IPA,
		    QMI_IPA_SVC_VERS, QMI_IPA_MODEM_INSTANCE) != 0) {
			return EIO;
		}
		annibale_qrtr_fresh();
		clock_interval_to_deadline(8, NSEC_PER_SEC, &ipa_qmi_deadline);
	}

	const struct ipa_mem_part_cfg *mp = ipa_hw_mem_part(annibale_platform_is_waffle());
	struct ipa_qmi_init_params params = {
		.smem_restr_bytes = ipa_sram_cfg.smem_restr_bytes,
		.wan_cons_ep = IPA_EP_WAN_RX,
		.q6_smem_size = mp->q6_smem_size,
		.per_stats_smem_pa = ipa_per_stats_smem_pa,
		.per_stats_smem_size = ipa_per_stats_smem_pa != 0 ? IPA_PER_STATS_SMEM_SIZE : 0u,
		.is_ssr_bootup = ipa_ssr_generation > 0u,
		.mem_part = mp,
	};

	lck_mtx_lock(&ipa_qmi_lock);
	bool sent_now = ipa_qmi_queue_init_modem(&ipa_qmi_ctx, &params);
	uint16_t sent_txn = ipa_qmi_ctx.pending_init_txn;
	uint32_t srv_node = ipa_qmi_ctx.modem_srv_node, srv_port = ipa_qmi_ctx.modem_srv_port;
	ipa_qmi_maybe_send_master_ind(&ipa_qmi_ctx);
	bool srv_present = ipa_qmi_ctx.modem_srv_present;
	bool init_sent = ipa_qmi_ctx.init_req_sent;
	bool init_ok = ipa_qmi_ctx.init_resp_ok;
	bool failed = ipa_qmi_ctx.init_failed;
	bool pending = ipa_qmi_ctx.modem_init_pending;
	bool ready = ipa_qmi_handshake_ready(&ipa_qmi_ctx);
	bool ind_c = ipa_qmi_ctx.ind_client_present;
	bool want_ind = ipa_qmi_ctx.want_master_init_ind;
	bool ind_sent = ipa_qmi_ctx.master_ind_sent;
	bool cmplt = ipa_qmi_ctx.modem_init_cmplt;
	lck_mtx_unlock(&ipa_qmi_lock);

	if (ipa_qmi_flush_tx() != 0) {
		return EIO;
	}
	if (sent_now) {
		printf("annibale-ipa: QMI 0x31 INIT_MODEM_DRIVER sent txn=%u -> node=%u port=%u restr=%#x stats_pa=%#x\n",
		    sent_txn, srv_node, srv_port, params.smem_restr_bytes, params.per_stats_smem_pa);
		clock_interval_to_deadline(8, NSEC_PER_SEC, &ipa_qmi_deadline);
	}
	if (failed) {
		printf("annibale-ipa: QMI 0x31 INIT_MODEM_DRIVER rejected by MPSS\n");
		return EIO;
	}
	if (ready) {
		printf("annibale-ipa: QMI 0x31 handshake ready (master_ind=%d modem_cmplt=%d ssr=%u)\n",
		    ind_sent, cmplt, ipa_ssr_generation);
		return 0;
	}
	if (mach_absolute_time() >= ipa_qmi_deadline) {
		printf("annibale-ipa: QMI 0x31 handshake timed out (srv=%d sent=%d ok=%d pend=%d cmplt=%d ind=%d/%d/%d)\n",
		    srv_present, init_sent, init_ok, pending, cmplt, ind_c, want_ind, ind_sent);
		return ETIMEDOUT;
	}
	return EINPROGRESS;
}

static void
ipa_data_close_qmi_ports(void)
{
	if (ipa_dpm_qrtr_port != NULL) {
		annibale_qrtr.close(ipa_dpm_qrtr_port);
		ipa_dpm_qrtr_port = NULL;
	}
	if (ipa_qmi_clnt_port != NULL) {
		annibale_qrtr.close(ipa_qmi_clnt_port);
		ipa_qmi_clnt_port = NULL;
	}
	if (ipa_qmi_srv_port != NULL) {
		annibale_qrtr.close(ipa_qmi_srv_port);
		ipa_qmi_srv_port = NULL;
	}
}

static int
ipa_data_gsi_imm_setup_step(void)
{
	int rc = ipa_data_gsi_imm_setup();
#ifdef KERNEL
	if (rc == 0 && annibale_platform_is_waffle()) {
		uint16_t modt = 0u;
		uint8_t modc = 1u;
		waffle_ipa_irq_mod_cfg(&modt, &modc);
		annibale_gsi_evt_ring_set_mod(IPA_GSI_WAN_EVT_RING, modt, modc);
	}
#endif
	return rc;
}

static const struct ipa_bringup_ops ipa_data_ops = {
	ipa_data_power_acquire, ipa_data_smmu_map, ipa_data_pas_load, ipa_data_mmio_verify,
	ipa_data_gsi_prep, ipa_data_gsi_imm_setup_step, ipa_data_dpm_open, ipa_data_qmi_handshake,
	ipa_data_ep_setup,
};

/* Gather the pre-power checklist at runtime. IPA/GSI MMIO stays untouched until clocks are on. */
static void
ipa_data_preflight(struct ipa_bringup_preflight *p)
{
	const uint8_t *aux = NULL;
	uint32_t aux_len = 0;
	uint32_t addr = annibale_cmd_db_lookup("IP0", &aux, &aux_len);

	*p = (struct ipa_bringup_preflight){ 0 };
	p->ip0_present = addr != 0;
	p->ip0_bcm = ((addr >> 16) & 7u) == 5u;
	p->ip0_quantize_ok = ipa_ip0_vote(addr, aux, aux_len) != 0;
	if (ipa_smmu_ops == NULL) {
		annibale_ipa_smmu_register();
	}
	p->smmu_sid_owned = ipa_smmu_probe_pair(ipa_smmu_ops, IPA_SMMU_AP_SID, IPA_SMMU_UC_SID,
	    NULL, NULL) == 0;
	p->gsi_ee_confirmed = p->smmu_sid_owned;
}

static void
annibale_ipa_modem_stop_locked(void)
{
	__atomic_store_n(&ipa_data_is_ready, false, __ATOMIC_RELEASE);
	annibale_modem_smp2p_set_ipa_clk(true, false);
	if (ipa_diag_port != NULL) {
		annibale_qrtr.close(ipa_diag_port);
		ipa_diag_port = NULL;
	}
	ipa_diag_opened = false;
	ipa_data_close_qmi_ports();
	if (ipa_bringup_state.gsi_ready || ipa_bringup_state.imm_ready ||
	    __atomic_load_n(&ipa_gsi_dma_active, __ATOMIC_ACQUIRE)) {
		ipa_data_gsi_teardown(false);
	}
	if (ipa_bringup_state.stage == IPA_BRINGUP_IDLE) {
		return;
	}
	/* Allow clean SSR re-bringup from GSI stage only if all GSI DMA channels confirmed stopped. */
	if (ipa_bringup_state.pas_loaded && ipa_bringup_state.mmio_verified &&
	    !__atomic_load_n(&ipa_gsi_dma_active, __ATOMIC_ACQUIRE)) {
		ipa_ssr_generation++;
		ipa_bringup_state.stage = IPA_BRINGUP_GSI;
		ipa_bringup_state.resume_stage = IPA_BRINGUP_IDLE;
		ipa_bringup_state.stop = IPA_STOP_NONE;
		ipa_bringup_state.gsi_ready = false;
		ipa_bringup_state.imm_ready = false;
		ipa_bringup_state.dpm_opened = false;
		ipa_bringup_state.qmi_ready = false;
		return;
	}
	ipa_bringup_state.stage = IPA_BRINGUP_FAILED;
	ipa_data_requested = false;
}

void
annibale_ipa_modem_stop(void)
{
	lck_mtx_lock(&ipa_bringup_lock);
	annibale_ipa_modem_stop_locked();
	lck_mtx_unlock(&ipa_bringup_lock);
}

/*
 * Orderly loader-return teardown: called ONLY from loader_prepare_orderly_return() after
 * annibale_modem_stop() has already halted MPSS. Tears down GSI and releases Waffle IPA
 * power/BCM votes without affecting runtime SSR or DPM/QMI re-bringup paths.
 */
void annibale_ipa_modem_return_stop(void);

void
annibale_ipa_modem_return_stop(void)
{
	lck_mtx_lock(&ipa_bringup_lock);
	annibale_ipa_modem_stop_locked();
#ifdef KERNEL
	if (annibale_platform_is_waffle() &&
	    !__atomic_load_n(&ipa_gsi_dma_active, __ATOMIC_ACQUIRE)) {
		waffle_ipa_power_release();
	}
#endif
	lck_mtx_unlock(&ipa_bringup_lock);
}

void
annibale_ipa_modem_step(void)
{
	struct ipa_bringup_preflight p = { 0 };

	lck_mtx_lock(&ipa_bringup_lock);
	if (ipa_diag_requested && !ipa_diag_opened) {
		ipa_observe_services();
	}
	if (!ipa_data_requested || ipa_hold_active || ipa_bringup_state.stage == IPA_BRINGUP_FAILED) {
		lck_mtx_unlock(&ipa_bringup_lock);
		return;
	}
	if (ipa_bringup_state.stage == IPA_BRINGUP_HALTED) {
		(void)ipa_qmi_flush_tx();
		lck_mtx_unlock(&ipa_bringup_lock);
		return;
	}
	if (ipa_bringup_state.stage == IPA_BRINGUP_READY) {
		lck_mtx_lock(&ipa_dpm_lock);
		bool dpm_online = ipa_dpm_client.opened;
		lck_mtx_unlock(&ipa_dpm_lock);
		lck_mtx_lock(&ipa_qmi_lock);
		bool qmi_online = ipa_qmi_ctx.modem_srv_present;
		lck_mtx_unlock(&ipa_qmi_lock);
		if (!dpm_online || !qmi_online) {
			ipa_bringup_state.stop = !dpm_online ? IPA_STOP_DPM : IPA_STOP_QMI;
			annibale_ipa_modem_stop_locked();
			lck_mtx_unlock(&ipa_bringup_lock);
			return;
		}
		(void)ipa_qmi_flush_tx();
#ifdef KERNEL
		if (annibale_platform_is_waffle() && waffle_ipa_irq_active()) {
			lck_mtx_unlock(&ipa_bringup_lock);
			return;
		}
#endif
		/* Drain GSI event batches (up to 16 on waffle, 4 on K90) under ipa_evt_lock, then deliver serialized. */
		unsigned max_batches = annibale_platform_is_waffle() ? 16u : 4u;
		unsigned drained = 0;
		lck_mtx_lock(&ipa_evt_lock);
#ifdef KERNEL
		struct ipa_rx_batch rx_batch = { 0 };
		ipa_rx_active_batch = &rx_batch;
#endif
		for (unsigned batch = 0; batch < max_batches; batch++) {
			unsigned n = ipa_gsi_evt_poll(&ipa_rx_ring, ipa_data_rx_feed, &ipa_data_dispatch);
			if (n == 0u) {
				break;
			}
			drained += n;
		}
#ifdef KERNEL
		ipa_rx_active_batch = NULL;
		(void)ipa_rx_pending_enqueue(&rx_batch);
#endif
		lck_mtx_unlock(&ipa_evt_lock);
		if (drained != 0u) {
			ipa_note_activity();
		}
		lck_mtx_unlock(&ipa_bringup_lock);
#ifdef KERNEL
		ipa_rx_pending_flush(false);
#endif
		return;
	}
	if (ipa_bringup_state.stage == IPA_BRINGUP_IDLE) {
		annibale_ipa_ep_register_default();
		ipa_data_preflight(&p);
		p.endpoints_valid = ipa_data_ep_validate() == 0;
	}
	if (ipa_bringup_state.stage == IPA_BRINGUP_SMMU) {
		annibale_ipa_smmu_register();
	}
	int rc = ipa_bringup_step(&ipa_bringup_state, &ipa_data_ops, &p);
	if (rc == EINPROGRESS ||
	    (rc == 0 && ipa_bringup_state.stage != IPA_BRINGUP_READY &&
	     ipa_bringup_state.stage != IPA_BRINGUP_HALTED)) {
		lck_mtx_unlock(&ipa_bringup_lock);
		return;
	}
	printf("annibale-ipa: data bring-up stage=%d resume=%d stop=%d cap=%u pwr=%d smmu=%d pas=%d mmio=%d gsi=%d imm=%d dpm=%d qmi=%d\n",
	    (int)ipa_bringup_state.stage, (int)ipa_bringup_state.resume_stage,
	    (int)ipa_bringup_state.stop, ipa_bringup_state.max_stage,
	    ipa_bringup_state.power_acquired, ipa_bringup_state.smmu_mapped,
	    ipa_bringup_state.pas_loaded, ipa_bringup_state.mmio_verified,
	    ipa_bringup_state.gsi_ready, ipa_bringup_state.imm_ready,
	    ipa_bringup_state.dpm_opened, ipa_bringup_state.qmi_ready);
	if (ipa_bringup_state.stage == IPA_BRINGUP_READY) {
		annibale_ipa_set_tx_handler(ipa_gsi_tx_submit, 0);
#ifdef KERNEL
		if (annibale_platform_is_waffle()) {
#ifdef IPA_TX_BATCH_SUPPORTED
			annibale_ipa_set_tx_batch_handler(ipa_gsi_tx_submit_mbuf_opt, ipa_gsi_tx_flush_db);
#else
			annibale_ipa_set_tx_mbuf_handler(ipa_gsi_tx_submit_mbuf);
#endif
		}
#endif
		__atomic_store_n(&ipa_data_is_ready, true, __ATOMIC_RELEASE);
#ifdef KERNEL
		if (annibale_platform_is_waffle()) {
			waffle_ipa_irq_start();
		}
#endif
	} else if (ipa_bringup_state.stage == IPA_BRINGUP_FAILED) {
		ipa_data_close_qmi_ports();
		if (__atomic_load_n(&ipa_gsi_dma_active, __ATOMIC_ACQUIRE)) {
			ipa_data_gsi_teardown(false);
		}
	}
	lck_mtx_unlock(&ipa_bringup_lock);
}

SYSCTL_DECL(_kern_annibale);

static int
annibale_ipa_flag_sysctl(struct sysctl_req *req, bool *flag, bool reject_if_failed)
{
	lck_mtx_lock(&ipa_bringup_lock);
	int val = *flag ? 1 : 0;
	lck_mtx_unlock(&ipa_bringup_lock);
	int changed = 0, err = sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err != 0 || !changed) {
		return err;
	}
	if (val != 0 && val != 1) {
		return EINVAL;
	}
	lck_mtx_lock(&ipa_bringup_lock);
	if (reject_if_failed && val == 1 && ipa_bringup_state.stage == IPA_BRINGUP_FAILED) {
		lck_mtx_unlock(&ipa_bringup_lock);
		return EIO;
	}
	*flag = val == 1;
	lck_mtx_unlock(&ipa_bringup_lock);
	return 0;
}

static int
annibale_ipa_data_sysctl(__unused struct sysctl_oid *o, __unused void *a1, __unused int a2, struct sysctl_req *req)
{
	return annibale_ipa_flag_sysctl(req, &ipa_data_requested, true);
}

static int
annibale_ipa_hold_sysctl(__unused struct sysctl_oid *o, __unused void *a1, __unused int a2, struct sysctl_req *req)
{
	return annibale_ipa_flag_sysctl(req, &ipa_hold_active, false);
}

static int
annibale_ipa_stage_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	lck_mtx_lock(&ipa_bringup_lock);
	int val = (int)ipa_bringup_state.max_stage;
	lck_mtx_unlock(&ipa_bringup_lock);

	int changed = 0;
	int err = sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err != 0 || !changed) {
		return err;
	}
	if (val < 0 || val > 255 || ipa_stage_cap_rank((uint8_t)val) == 0u) {
		return EINVAL;
	}
	lck_mtx_lock(&ipa_bringup_lock);
	err = ipa_bringup_set_cap(&ipa_bringup_state, (uint8_t)val);
	if (err == 0 && val > 0 && ipa_bringup_state.stage != IPA_BRINGUP_FAILED) {
		ipa_data_requested = true;
		ipa_hold_active = false;
	}
	lck_mtx_unlock(&ipa_bringup_lock);
	return err;
}

static int
annibale_ipa_status_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	char text[256];

	lck_mtx_lock(&ipa_bringup_lock);
	int len = snprintf(text, sizeof(text),
	    "req=%d hold=%d stage=%d resume=%d stop=%d cap=%u ready=%d pwr=%d smmu=%d(%u/%u) pas=%d mmio=%d gsi=%d imm=%d dpm=%d qmi=%d ver=%#x sram=%#x/%#x gsi_cap=%u/%u tx=%llu/%llu rx=%llu/%llu txc=%llu rxe=%llu/%llu",
	    ipa_data_requested ? 1 : 0, ipa_hold_active ? 1 : 0,
	    (int)ipa_bringup_state.stage, (int)ipa_bringup_state.resume_stage,
	    (int)ipa_bringup_state.stop, ipa_bringup_state.max_stage,
	    __atomic_load_n(&ipa_data_is_ready, __ATOMIC_ACQUIRE) ? 1 : 0,
	    ipa_bringup_state.power_acquired ? 1 : 0, ipa_bringup_state.smmu_mapped ? 1 : 0,
	    ipa_smmu_last_slot, ipa_smmu_last_bank,
	    ipa_bringup_state.pas_loaded ? 1 : 0, ipa_bringup_state.mmio_verified ? 1 : 0,
	    ipa_bringup_state.gsi_ready ? 1 : 0, ipa_bringup_state.imm_ready ? 1 : 0,
	    ipa_bringup_state.dpm_opened ? 1 : 0,
	    ipa_bringup_state.qmi_ready ? 1 : 0, ipa_sram_cfg.ipa_version,
	    ipa_sram_cfg.smem_sz, ipa_sram_cfg.smem_restr_bytes,
	    ipa_gsi_hw_info & 0xffffu, ipa_gsi_hw_info >> 16,
	    (unsigned long long)__atomic_load_n(&ipa_state.tx_pkts, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&ipa_state.tx_drops, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&ipa_state.rx_pkts, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&ipa_state.rx_drops, __ATOMIC_RELAXED),
	    (unsigned long long)ipa_tx_cmpl_cnt,
	    (unsigned long long)ipa_rx_evt_cnt, (unsigned long long)ipa_rx_err_cnt);
	lck_mtx_unlock(&ipa_bringup_lock);
	if (len < 0) {
		return EIO;
	}
	size_t out_len = (size_t)len + 1u < sizeof(text) ? (size_t)len + 1u : sizeof(text);
	return SYSCTL_OUT(req, text, out_len);
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, ipa_data, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, annibale_ipa_data_sysctl, "I", "Enable IPA 5.5 WAN data bring-up");
SYSCTL_PROC(_kern_annibale, OID_AUTO, ipa_hold, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, annibale_ipa_hold_sysctl, "I", "Hold IPA bring-up until userspace trigger");
SYSCTL_PROC(_kern_annibale, OID_AUTO, ipa_stage, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, annibale_ipa_stage_sysctl, "I", "IPA stage cap (1..3 or 11..18) and single-step trigger");
SYSCTL_PROC(_kern_annibale, OID_AUTO, ipa_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, annibale_ipa_status_sysctl, "A", "IPA bring-up status snapshot");

static void
ipa_attach_pdp_ifnets(void)
{
	(void)proto_register_plumber(PF_INET, IFNET_FAMILY_CELLULAR, ipa_attach_proto, NULL);
	(void)proto_register_plumber(PF_INET6, IFNET_FAMILY_CELLULAR, ipa_attach_proto, NULL);

	for (unsigned unit = 0; unit < IPA_PDP_COUNT; unit++) {
		struct ipa_pdp_ctx *ctx = &ipa_pdp[unit];
		char uniqueid[32];
		struct ifnet_init_eparams init = {
			.ver = IFNET_INIT_CURRENT_VERSION, .len = sizeof(init),
			.flags = 0,
			.name = "pdp_ip", .unit = unit,
			.family = IFNET_FAMILY_CELLULAR, .subfamily = IFNET_SUBFAMILY_ANY,
			.type = IFT_CELLULAR, .start = ipa_start, .demux = ipa_demux,
			.add_proto = ipa_add_proto, .del_proto = ipa_del_proto,
			.framer_extended = ipa_framer, .ioctl = ipa_ioctl,
			.output_sched_model = IFNET_SCHED_MODEL_NORMAL,
			.sndq_maxlen = 512,
		};
		ifnet_t ifp = NULL;
		errno_t error;

		snprintf(uniqueid, sizeof(uniqueid), "annibale-pdp_ip%u", unit);
		init.uniqueid = uniqueid;
		init.uniqueid_len = (uint32_t)strlen(uniqueid);
		ctx->mux_id = (uint8_t)(unit + 1);
		ctx->mtu = IPA_DEFAULT_MTU;
		error = ifnet_allocate_extended(&init, &ifp);
		if (error != 0) {
			printf("annibale-ipa: failed to allocate pdp_ip%u (err=%d)\n", unit, error);
			if (unit == 0) {
				return;
			}
			continue;
		}
		ifnet_set_capabilities_enabled(ifp, 0, -1);
		ifnet_set_addrlen(ifp, 0);
		ifnet_set_baudrate(ifp, 2500ULL * 1000ULL * 1000ULL);
		ifnet_set_mtu(ifp, IPA_DEFAULT_MTU);
		ifnet_set_flags(ifp, IFF_POINTOPOINT | IFF_MULTICAST | IFF_SIMPLEX, 0xffff);
		ifnet_set_hdrlen(ifp, 0);
		ifnet_set_offload(ifp, 0);

		error = ifnet_attach(ifp, NULL);
		if (error != 0) {
			printf("annibale-ipa: failed to attach pdp_ip%u (err=%d)\n", unit, error);
			ifnet_release(ifp);
			if (unit == 0) {
				return;
			}
			continue;
		}
		bpfattach(ifp, DLT_RAW, 0);
		ctx->ifp = ifp;
		printf("annibale-ipa: pdp_ip%u attached (mux_id=%u, mtu=%u)\n",
		    unit, ctx->mux_id, IPA_DEFAULT_MTU);
	}
	ipa_ifp = ipa_pdp[0].ifp;
}

void
annibale_ipa_init(void)
{
	uint32_t mpss_diag = 0;
	uint32_t ipa_data_arg = 0;
	uint32_t ipa_hold_arg = 0;
	uint32_t ipa_stage_arg = 0;

	if (ipa_inited) {
		return;
	}
	if (annibale_platform_is_waffle()) {
		ipa_inited = true;
		waffle_ipa_init();
		return;
	}
	if (!annibale_platform_is_annibale()) {
		return;
	}
	ipa_inited = true;

	if (PE_parse_boot_argn("mpss_diag", &mpss_diag, sizeof(mpss_diag)) && mpss_diag == 1) {
		const uint8_t *aux = NULL;
		uint32_t aux_len = 0;
		uint32_t addr = annibale_cmd_db_lookup("IP0", &aux, &aux_len);
		printf("annibale-ipa: CMD_DB IP0 addr=%#x aux_len=%u vote_120mhz=%u\n",
		    addr, aux_len, ipa_ip0_vote(addr, aux, aux_len));
	}

	ipa_attach_pdp_ifnets();

	ipa_data_requested = PE_parse_boot_argn("ipa_data", &ipa_data_arg, sizeof(ipa_data_arg)) && ipa_data_arg == 1;
	ipa_hold_active = PE_parse_boot_argn("ipa_hold", &ipa_hold_arg, sizeof(ipa_hold_arg)) && ipa_hold_arg == 1;
	if (PE_parse_boot_argn("ipa_stage", &ipa_stage_arg, sizeof(ipa_stage_arg)) &&
	    ipa_stage_arg <= 255u && ipa_stage_cap_rank((uint8_t)ipa_stage_arg) != 0u) {
		ipa_bringup_state.max_stage = (uint8_t)ipa_stage_arg;
	}
	ipa_diag_requested = mpss_diag == 1;
	if (ipa_diag_requested) {
		struct ipa_bringup_preflight p;
		annibale_ipa_ep_register_default();
		ipa_data_preflight(&p);
		printf("annibale-ipa: preflight requested=%u hold=%u stage_cap=%u sid_owned=%u ee_confirmed=%u endpoints_valid=%u\n",
		    ipa_data_requested, ipa_hold_active, ipa_bringup_state.max_stage, p.smmu_sid_owned,
		    p.gsi_ee_confirmed, ipa_data_ep_validate() == 0);
	}
}

#endif /* _ANNIBALE_IPA_DATA_INC_ */
