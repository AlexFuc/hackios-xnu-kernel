#ifndef _ANNIBALE_IPA_HW_INC_
#define _ANNIBALE_IPA_HW_INC_

/*
 * IPA 5.5 core register, local SRAM partition, command-pipe table initialization, and Q6 SMEM
 * peripheral-stats table layout for SM8750 (annibale).
 *
 * Source contracts:
 *   - annibale.dts qcom,ipa@3e00000: reg ipa-base 0x03e00000 len 0x84000, ipa-cfg-offset 0x140000
 *     -> active IPA register window 0x03f40000..0x03fc4000; qcom,ipa-hw-ver 0x18 (IPA_HW_v5_5);
 *     qcom,platform-type 1 (MSM); qcom,modem-cfg-emb-pipe-flt; ipa_smmu_ap qcom,ipa-q6-smem-size
 *     0xd800 (SMEM_MODEM host 1, item 497).
 *   - ipam.ko (OS3.0.303.0.WPKCNXM) ipa_5_5_mem_part, ipa3_ep_mapping[22], ipahal_reg.c, ipahal.c,
 *     ipa3_peripheral_stats_init.
 */

#define IPA_REG_CFG_OFFSET                      0x00140000ULL
#define IPA_REG_PHYS                            (0x03e00000ULL + IPA_REG_CFG_OFFSET)
#define IPA_REG_SIZE                            0x00084000ULL

#define IPA_HW_REG_COMP_HW_VERSION              0x0040u
#define IPA_HW_REG_VERSION                      0x0044u
#define IPA_HW_REG_COMP_CFG                     0x0048u
#define IPA_HW_REG_ROUTE                        0x0054u
#define IPA_HW_REG_SHARED_MEM_SIZE              0x005cu
#define IPA_HW_REG_QSB_MAX_WRITES               0x0070u
#define IPA_HW_REG_QSB_MAX_READS                0x0074u
#define IPA_HW_REG_STATE_FETCHER                0x00c4u
#define IPA_HW_REG_STATE                        0x00d4u
#define IPA_HW_REG_STATE_GSI_AOS                0x00d8u
#define IPA_HW_REG_LOCAL_PKT_PROC_CNTXT_BASE    0x0478u
#define IPA_HW_REG_IDLE_INDICATION_CFG          0x04a8u
#define IPA_HW_REG_QTIME_TIMESTAMP_CFG          0x04acu
#define IPA_HW_REG_TIMERS_XO_CLK_DIV_CFG        0x04b0u
#define IPA_HW_REG_TIMERS_PULSE_GRAN_CFG        0x04b4u
#define IPA_HW_REG_SRC_RSRC_GRP_01(n)           (0x0500u + 0x20u * (n))
#define IPA_HW_REG_SRC_RSRC_GRP_23(n)           (0x0504u + 0x20u * (n))
#define IPA_HW_REG_SRC_RSRC_GRP_45(n)           (0x0508u + 0x20u * (n))
#define IPA_HW_REG_DST_RSRC_GRP_01(n)           (0x0600u + 0x20u * (n))
#define IPA_HW_REG_DST_RSRC_GRP_23(n)           (0x0604u + 0x20u * (n))
#define IPA_HW_REG_DST_RSRC_GRP_45(n)           (0x0608u + 0x20u * (n))
#define IPA_HW_REG_DST_RSRC_GRP_67(n)           (0x060cu + 0x20u * (n))
#define IPA_HW_REG_RSRC_GRP_CFG                 0x06a0u
#define IPA_HW_REG_RSRC_GRP_CFG_EXT             0x06a4u
#define IPA_HW_REG_FILTER_CACHE_CFG(n)          (0x105cu + 0x80u * (n))
#define IPA_HW_REG_ROUTER_CACHE_CFG(n)          (0x1070u + 0x80u * (n))
#define IPA_HW_REG_SRAM_BASE                    0x10000u

/* IPA_HW_v5_5 (hw_type_index = 22) core QSB, timer, DCD, and cache-mask constants from K90 ipam.ko. */
#define IPA_QSB_MAX_WRITES_V55                  0x0000008cu
#define IPA_QTIME_TIMESTAMP_CFG_V55             0x00180e00u
#define IPA_TIMERS_PULSE_GRAN_CFG_V55           0x00000b63u
#define IPA_TIMERS_XO_CLK_DIV_EN_BIT            (1u << 31)
#define IPA_TIMERS_XO_CLK_DIV_MASK              0x000001ffu
#define IPA_IDLE_INDICATION_CFG_V55             0x00000100u
#define IPA_CACHE_CFG_TUPLE_MASK_V55            0x0000007fu

#define IPA_COMP_CFG_ENABLE_BIT                 (1u << 0)
#define IPA_COMP_CFG_GSI_MULTI_INORDER_RD_DIS   (1u << 7)
#define IPA_COMP_CFG_GSI_MULTI_INORDER_WR_DIS   (1u << 8)

#define IPA_ROUTE_DEF_PIPE_SHFT                 0u
#define IPA_ROUTE_FRAG_DEF_PIPE_SHFT            8u
#define IPA_ROUTE_DEF_RETAIN_HDR_BIT            (1u << 27)

/* Exact ipa_5_5_mem_part offsets and sizes extracted from K90 ipam.ko. */
#define IPA_MEM55_EMPTY_RULE_OFST               0x1000u
#define IPA_MEM55_V4_FLT_HASH_OFST              0x1288u
#define IPA_MEM55_V4_FLT_HASH_SIZE              0x0078u
#define IPA_MEM55_V4_FLT_NHASH_OFST             0x1308u
#define IPA_MEM55_V4_FLT_NHASH_SIZE             0x0078u
#define IPA_MEM55_V6_FLT_HASH_OFST              0x1388u
#define IPA_MEM55_V6_FLT_HASH_SIZE              0x0078u
#define IPA_MEM55_V6_FLT_NHASH_OFST             0x1408u
#define IPA_MEM55_V6_FLT_NHASH_SIZE             0x0078u
#define IPA_MEM55_RT_NUM_INDEX                  19u
#define IPA_MEM55_MODEM_RT_INDEX_HI             10u
#define IPA_MEM55_V4_RT_HASH_OFST               0x1488u
#define IPA_MEM55_V4_RT_HASH_SIZE               0x0098u
#define IPA_MEM55_V4_RT_NHASH_OFST              0x1528u
#define IPA_MEM55_V4_RT_NHASH_SIZE              0x0098u
#define IPA_MEM55_V6_RT_HASH_OFST               0x15c8u
#define IPA_MEM55_V6_RT_HASH_SIZE               0x0098u
#define IPA_MEM55_V6_RT_NHASH_OFST              0x1668u
#define IPA_MEM55_V6_RT_NHASH_SIZE              0x0098u
#define IPA_MEM55_MODEM_HDR_OFST                0x1708u
#define IPA_MEM55_MODEM_HDR_SIZE                0x0240u
#define IPA_MEM55_APPS_HDR_OFST                 0x1948u
#define IPA_MEM55_APPS_HDR_SIZE                 0x01e0u
#define IPA_MEM55_MODEM_PROC_CTX_OFST           0x1b40u
#define IPA_MEM55_MODEM_PROC_CTX_SIZE           0x0b20u
#define IPA_MEM55_APPS_PROC_CTX_OFST            0x2660u
#define IPA_MEM55_APPS_PROC_CTX_SIZE            0x0200u
#define IPA_MEM55_STATS_QUOTA_Q6_OFST           0x2868u
#define IPA_MEM55_STATS_QUOTA_Q6_SIZE           0x0060u
#define IPA_MEM55_STATS_FNR_OFST                0x2cd0u
#define IPA_MEM55_STATS_FNR_Q6_START            128u
#define IPA_MEM55_STATS_FNR_Q6_COUNT            68u
#define IPA_MEM55_STATS_FNR_Q6_END              (IPA_MEM55_STATS_FNR_Q6_START + IPA_MEM55_STATS_FNR_Q6_COUNT - 1u)
#define IPA_MEM55_STATS_FNR_Q6_SIZE             (IPA_MEM55_STATS_FNR_Q6_COUNT * 16u)
#define IPA_MEM55_STATS_DROP_OFST               0x3910u
#define IPA_MEM55_STATS_DROP_SIZE               0x0020u
#define IPA_MEM55_MODEM_MEM_OFST                0x3938u
#define IPA_MEM55_MODEM_MEM_SIZE                0x0d48u
#define IPA_MEM55_PDN_CONFIG_OFST               0x4f88u
#define IPA_MEM55_PDN_CONFIG_SIZE               0x0050u
#define IPA_MEM55_END_OFST                      0x4fd8u

/* Non-MHI MSM filter-capable endpoints on IPA 5.5: {1, 2, 5, 6, 7, 10, 12, 15}. */
#define IPA_MEM55_EP_FLT_BITMAP                 0x000094e6ULL
#define IPA_MEM55_EP_FLT_NUM                    8u
#define IPA_MEM55_SRAM_CANARY                   0xdeadbeefu
/* Local SRAM table address encoding (ipa_fltrt_create_tbl_addr(in_sys=false, 0x1000)). */
#define IPA_MEM55_EMPTY_LCL_TBL_ADDR            (((uint64_t)(IPA_MEM55_EMPTY_RULE_OFST >> 3) << 7) | 1ULL)

/* Immediate command opcodes and GSI TRE type (ipahal.c / gsi.h). */
#define IPA_IMM_OP_IP_V4_FILTER_INIT            3u
#define IPA_IMM_OP_IP_V6_FILTER_INIT            4u
#define IPA_IMM_OP_IP_V4_ROUTING_INIT           7u
#define IPA_IMM_OP_IP_V6_ROUTING_INIT           8u
#define IPA_IMM_OP_HDR_INIT_LOCAL               9u
#define IPA_IMM_OP_DMA_SHARED_MEM               19u
#define IPA_GSI_RE_IMMD_CMD                     0x3u
#define IPA_GSI_TRE_FLAGS_IMM                   0x200u  /* EOT */

/* SMEM item for Q6 IPA filter/peripheral stats in APPS<->MPSS partition. */
#define IPA_Q6_SMEM_HOST_MPSS                   1u
#define IPA_Q6_SMEM_ITEM_FILTER_TABLE           497u
#define IPA_Q6_SMEM_SIZE                        0xd800u
#define IPA_Q6_SMEM_SIZE_WAFFLE                 0xb000u
#define IPA_PER_STATS_SMEM_SIZE                 2048u

/*
 * Platform-specific IPA 5.5 SRAM tail offsets & Q6 SMEM sizing.
 * SM8750 (annibale / K90) and SM8650 (pineapple / OnePlus 12 waffle) share identical IPA 5.5
 * hardware registers, GSI v5.5 EE0 offsets, endpoints, and SRAM offsets up to STATS_FNR_OFST
 * (0x2cd0), but diverge in Q6 FNR count (68 vs 52) which shifts DROP/MODEM/PDN by -0xa0 and
 * changes PDN_CONFIG_SIZE (0x50 vs 0x100), END_OFST (0x4fd8 vs 0x4fe8), and Q6 SMEM (0xd800 vs 0xb000).
 */
struct ipa_mem_part_cfg {
	uint32_t fnr_q6_count;
	uint32_t fnr_q6_end;
	uint32_t fnr_q6_size;
	uint32_t stats_drop_ofst;
	uint32_t stats_drop_size;
	uint32_t modem_mem_ofst;
	uint32_t modem_mem_size;
	uint32_t pdn_config_ofst;
	uint32_t pdn_config_size;
	uint32_t end_ofst;
	uint32_t q6_smem_size;
};

static const struct ipa_mem_part_cfg ipa_mem_part_k90 = {
	.fnr_q6_count    = IPA_MEM55_STATS_FNR_Q6_COUNT,
	.fnr_q6_end      = IPA_MEM55_STATS_FNR_Q6_END,
	.fnr_q6_size     = IPA_MEM55_STATS_FNR_Q6_SIZE,
	.stats_drop_ofst = IPA_MEM55_STATS_DROP_OFST,
	.stats_drop_size = IPA_MEM55_STATS_DROP_SIZE,
	.modem_mem_ofst  = IPA_MEM55_MODEM_MEM_OFST,
	.modem_mem_size  = IPA_MEM55_MODEM_MEM_SIZE,
	.pdn_config_ofst = IPA_MEM55_PDN_CONFIG_OFST,
	.pdn_config_size = IPA_MEM55_PDN_CONFIG_SIZE,
	.end_ofst        = IPA_MEM55_END_OFST,
	.q6_smem_size    = IPA_Q6_SMEM_SIZE,
};

/* OnePlus 12 (waffle, SM8650 pineapple) verified from stock ipam.ko ipa_5_5_mem_part & live-dts.txt. */
static const struct ipa_mem_part_cfg ipa_mem_part_waffle = {
	.fnr_q6_count    = 52u,
	.fnr_q6_end      = IPA_MEM55_STATS_FNR_Q6_START + 52u - 1u,
	.fnr_q6_size     = 52u * 16u,
	.stats_drop_ofst = 0x3870u,
	.stats_drop_size = 0x0020u,
	.modem_mem_ofst  = 0x3898u,
	.modem_mem_size  = 0x0d48u,
	.pdn_config_ofst = 0x4ee8u,
	.pdn_config_size = 0x0100u,
	.end_ofst        = 0x4fe8u,
	.q6_smem_size    = IPA_Q6_SMEM_SIZE_WAFFLE,
};

static inline const struct ipa_mem_part_cfg *
ipa_hw_mem_part(bool is_waffle)
{
	return is_waffle ? &ipa_mem_part_waffle : &ipa_mem_part_k90;
}

struct ipa_sram_info {
	uint32_t ipa_version;
	uint32_t shared_mem_raw;
	uint32_t smem_sz;
	uint32_t smem_restr_bytes;
};

/*
 * Parse and validate IPA_VERSION (+0x44) and IPA_SHARED_MEM_SIZE (+0x5c) against the active
 * platform's ipa_5_5_mem_part and the 0x84000 register window.
 */
static int
ipa_hw_validate_sram_for(const struct ipa_ep_ops *ops, const struct ipa_mem_part_cfg *mp,
    struct ipa_sram_info *out)
{
	if (ops == NULL || ops->rd == NULL || out == NULL) {
		return EINVAL;
	}
	if (mp == NULL) {
		mp = &ipa_mem_part_k90;
	}
	uint32_t ver = ops->rd(IPA_HW_REG_VERSION);
	uint32_t raw = ops->rd(IPA_HW_REG_SHARED_MEM_SIZE);
	if (ver == 0u || ver == 0xffffffffu || raw == 0u || raw == 0xffffffffu) {
		return EIO;
	}
	uint32_t smem_sz = (raw & 0xffffu) * 8u;
	uint32_t restr = (raw >> 16) * 8u;
	if (smem_sz < mp->end_ofst ||
	    (uint64_t)IPA_HW_REG_SRAM_BASE + restr + smem_sz > IPA_REG_SIZE) {
		return ENOSPC;
	}
	*out = (struct ipa_sram_info){
		.ipa_version = ver,
		.shared_mem_raw = raw,
		.smem_sz = smem_sz,
		.smem_restr_bytes = restr,
	};
	return 0;
}

static inline int
ipa_hw_validate_sram(const struct ipa_ep_ops *ops, struct ipa_sram_info *out)
{
	return ipa_hw_validate_sram_for(ops, &ipa_mem_part_k90, out);
}

static inline void
ipa_hw_sram_wr(const struct ipa_ep_ops *ops, uint32_t restr, uint32_t sram_off, uint32_t val)
{
	ops->wr(IPA_HW_REG_SRAM_BASE + restr + sram_off, val);
}

static void
ipa_hw_sram_zero_range(const struct ipa_ep_ops *ops, uint32_t restr, uint32_t off, uint32_t len)
{
	for (uint32_t i = 0; i < len; i += 4u) {
		ipa_hw_sram_wr(ops, restr, off + i, 0u);
	}
}

/*
 * Program IPA 5.5 core QSB/timer/DCD/resource-group registers (ipa3_init_hw, ipa3_enable_dcd,
 * ipa3_set_resorce_groups_min_max_limits, ipa3_set_resorce_groups_config, IPA_COMP_CFG, IPA_ROUTE)
 * and initialize local SRAM canaries, empty rule terminator at +0x1000, and zeroed modem regions.
 */
static int
ipa_hw_init_core_and_sram_for(const struct ipa_ep_ops *ops, const struct ipa_sram_info *sram,
    const struct ipa_mem_part_cfg *mp)
{
	static const uint32_t src_rsrc_v55[5][3] = {
		{ 0x0a040903u, 0x00000000u, 0x3f003f01u },
		{ 0x0c0c0909u, 0x00000000u, 0x00000a0au },
		{ 0x18180909u, 0x00000000u, 0x00001414u },
		{ 0x3f003f00u, 0x3f003f00u, 0x3f003f01u },
		{ 0x10101616u, 0x00000000u, 0x00001010u },
	};
	static const uint32_t dst_rsrc_v55[3][4] = {
		{ 0x05050606u, 0x00000000u, 0x00000000u, 0x00002727u },
		{ 0x03000300u, 0x00000000u, 0x00000000u, 0x00000000u },
		{ 0x3f003f00u, 0x00000000u, 0x00000000u, 0x00000000u },
	};
	static const uint32_t common_canaries[] = {
		IPA_MEM55_V4_FLT_HASH_OFST - 4u, IPA_MEM55_V4_FLT_HASH_OFST,
		IPA_MEM55_V4_FLT_NHASH_OFST - 4u, IPA_MEM55_V4_FLT_NHASH_OFST,
		IPA_MEM55_V6_FLT_HASH_OFST - 4u, IPA_MEM55_V6_FLT_HASH_OFST,
		IPA_MEM55_V6_FLT_NHASH_OFST - 4u, IPA_MEM55_V6_FLT_NHASH_OFST,
		IPA_MEM55_V4_RT_HASH_OFST - 4u, IPA_MEM55_V4_RT_HASH_OFST,
		IPA_MEM55_V4_RT_NHASH_OFST - 4u, IPA_MEM55_V4_RT_NHASH_OFST,
		IPA_MEM55_V6_RT_HASH_OFST - 4u, IPA_MEM55_V6_RT_HASH_OFST,
		IPA_MEM55_V6_RT_NHASH_OFST - 4u, IPA_MEM55_V6_RT_NHASH_OFST,
		IPA_MEM55_MODEM_HDR_OFST - 4u, IPA_MEM55_MODEM_HDR_OFST,
		IPA_MEM55_MODEM_PROC_CTX_OFST - 4u, IPA_MEM55_MODEM_PROC_CTX_OFST,
		IPA_MEM55_STATS_QUOTA_Q6_OFST - 4u, IPA_MEM55_STATS_QUOTA_Q6_OFST,
	};

	static const uint8_t apps_flt_eps_v55[] = { 2u, 10u, 12u, 15u };

	if (mp == NULL) {
		mp = &ipa_mem_part_k90;
	}
	if (ops == NULL || ops->rd == NULL || ops->wr == NULL || sram == NULL ||
	    sram->smem_sz < mp->end_ofst) {
		return EINVAL;
	}
	ops->wr(IPA_HW_REG_QSB_MAX_WRITES, IPA_QSB_MAX_WRITES_V55);
	ops->wr(IPA_HW_REG_QSB_MAX_READS, ops->rd(IPA_HW_REG_QSB_MAX_READS) & 0xff000000u);
	ops->wr(IPA_HW_REG_QTIME_TIMESTAMP_CFG, IPA_QTIME_TIMESTAMP_CFG_V55);
	ops->wr(IPA_HW_REG_TIMERS_PULSE_GRAN_CFG, IPA_TIMERS_PULSE_GRAN_CFG_V55);
	uint32_t xo = ops->rd(IPA_HW_REG_TIMERS_XO_CLK_DIV_CFG);
	if ((xo & IPA_TIMERS_XO_CLK_DIV_EN_BIT) != 0) {
		ops->wr(IPA_HW_REG_TIMERS_XO_CLK_DIV_CFG, xo & IPA_TIMERS_XO_CLK_DIV_MASK);
	}
	ops->wr(IPA_HW_REG_TIMERS_XO_CLK_DIV_CFG,
	    (xo & IPA_TIMERS_XO_CLK_DIV_MASK) | IPA_TIMERS_XO_CLK_DIV_EN_BIT);

	/* On IPA 5.5 PAS 15 owns bit 0 (ENABLE); ipa3_init_hw sets only the GSI in-order bits. */
	uint32_t comp = ops->rd(IPA_HW_REG_COMP_CFG);
	comp |= IPA_COMP_CFG_GSI_MULTI_INORDER_RD_DIS |
	    IPA_COMP_CFG_GSI_MULTI_INORDER_WR_DIS;
	ops->wr(IPA_HW_REG_COMP_CFG, comp);
	ops->wr(IPA_HW_REG_IDLE_INDICATION_CFG, IPA_IDLE_INDICATION_CFG_V55);

	/*
	 * Program SRC/DST resource-group min/max credits. 0x82c4/0x82cc (RX_HPS_CLIENTS_DEPTH_0)
	 * sit in the TZ PAS 15 sequencer window and are skipped by ipam.ko when ver >= 4.0 and
	 * ipa_hw_mode == NORMAL (0).
	 */
	for (unsigned n = 0; n < 5u; n++) {
		ops->wr(IPA_HW_REG_SRC_RSRC_GRP_01(n), src_rsrc_v55[n][0]);
		ops->wr(IPA_HW_REG_SRC_RSRC_GRP_23(n), src_rsrc_v55[n][1]);
		ops->wr(IPA_HW_REG_SRC_RSRC_GRP_45(n), src_rsrc_v55[n][2]);
	}
	for (unsigned n = 0; n < 3u; n++) {
		ops->wr(IPA_HW_REG_DST_RSRC_GRP_01(n), dst_rsrc_v55[n][0]);
		ops->wr(IPA_HW_REG_DST_RSRC_GRP_23(n), dst_rsrc_v55[n][1]);
		ops->wr(IPA_HW_REG_DST_RSRC_GRP_45(n), dst_rsrc_v55[n][2]);
		ops->wr(IPA_HW_REG_DST_RSRC_GRP_67(n), dst_rsrc_v55[n][3]);
	}
	ops->wr(IPA_HW_REG_RSRC_GRP_CFG, 0u);
	ops->wr(IPA_HW_REG_RSRC_GRP_CFG_EXT, 0u);
	/* Preserve bits 31:7 (0x1070 + 0x80*n shares upper bits with ENDP_INIT_ULSO_CFG_n). */
	for (unsigned i = 0; i < sizeof(apps_flt_eps_v55) / sizeof(apps_flt_eps_v55[0]); i++) {
		uint32_t reg = IPA_HW_REG_FILTER_CACHE_CFG(apps_flt_eps_v55[i]);
		ops->wr(reg, ops->rd(reg) & ~IPA_CACHE_CFG_TUPLE_MASK_V55);
	}
	ops->wr(IPA_HW_REG_ROUTER_CACHE_CFG(0u),
	    ops->rd(IPA_HW_REG_ROUTER_CACHE_CFG(0u)) & ~IPA_CACHE_CFG_TUPLE_MASK_V55);
	for (unsigned k = IPA_MEM55_MODEM_RT_INDEX_HI + 1u; k < IPA_MEM55_RT_NUM_INDEX; k++) {
		uint32_t reg = IPA_HW_REG_ROUTER_CACHE_CFG(k);
		ops->wr(reg, ops->rd(reg) & ~IPA_CACHE_CFG_TUPLE_MASK_V55);
	}

	uint32_t route = (IPA_EP_WAN_RX << IPA_ROUTE_DEF_PIPE_SHFT) |
	    (IPA_EP_WAN_RX << IPA_ROUTE_FRAG_DEF_PIPE_SHFT) |
	    IPA_ROUTE_DEF_RETAIN_HDR_BIT;
	ops->wr(IPA_HW_REG_ROUTE, route);

	uint32_t r = sram->smem_restr_bytes;
	/* Zero the local empty-rule sentinel at +0x1000 referenced by 0x10001 table headers. */
	if (r >= 0x1000u) {
		ops->wr(IPA_HW_REG_SRAM_BASE + IPA_MEM55_EMPTY_RULE_OFST, 0u);
		ops->wr(IPA_HW_REG_SRAM_BASE + IPA_MEM55_EMPTY_RULE_OFST + 4u, 0u);
	}
	ipa_hw_sram_zero_range(ops, r, IPA_MEM55_EMPTY_RULE_OFST, 16u);
	for (unsigned i = 0; i < sizeof(common_canaries) / sizeof(common_canaries[0]); i++) {
		ipa_hw_sram_wr(ops, r, common_canaries[i], IPA_MEM55_SRAM_CANARY);
	}
	ipa_hw_sram_wr(ops, r, mp->modem_mem_ofst - 4u, IPA_MEM55_SRAM_CANARY);
	ipa_hw_sram_wr(ops, r, mp->modem_mem_ofst, IPA_MEM55_SRAM_CANARY);
	ipa_hw_sram_wr(ops, r, mp->pdn_config_ofst - 4u, IPA_MEM55_SRAM_CANARY);
	ipa_hw_sram_wr(ops, r, mp->pdn_config_ofst, IPA_MEM55_SRAM_CANARY);
	ipa_hw_sram_zero_range(ops, r, IPA_MEM55_MODEM_HDR_OFST,
	    IPA_MEM55_MODEM_HDR_SIZE + IPA_MEM55_APPS_HDR_SIZE);
	ipa_hw_sram_zero_range(ops, r, IPA_MEM55_MODEM_PROC_CTX_OFST,
	    IPA_MEM55_MODEM_PROC_CTX_SIZE + IPA_MEM55_APPS_PROC_CTX_SIZE);
	ipa_hw_sram_zero_range(ops, r, IPA_MEM55_STATS_QUOTA_Q6_OFST, IPA_MEM55_STATS_QUOTA_Q6_SIZE);
	ipa_hw_sram_zero_range(ops, r, mp->stats_drop_ofst, mp->stats_drop_size);
	ipa_hw_sram_zero_range(ops, r, mp->modem_mem_ofst, mp->modem_mem_size);
	ipa_hw_sram_zero_range(ops, r, mp->pdn_config_ofst, mp->pdn_config_size);
	if (IPA_HW_REG_SRAM_BASE + IPA_MEM55_STATS_FNR_OFST + mp->fnr_q6_size <= IPA_REG_SIZE) {
		for (uint32_t i = 0; i < mp->fnr_q6_size; i += 4u) {
			ops->wr(IPA_HW_REG_SRAM_BASE + IPA_MEM55_STATS_FNR_OFST + i, 0u);
		}
	}
	ops->wr(IPA_HW_REG_LOCAL_PKT_PROC_CNTXT_BASE, r + IPA_MEM55_MODEM_PROC_CTX_OFST);
	return 0;
}

static inline int
ipa_hw_init_core_and_sram(const struct ipa_ep_ops *ops, const struct ipa_sram_info *sram)
{
	return ipa_hw_init_core_and_sram_for(ops, sram, &ipa_mem_part_k90);
}

/* Build empty IPA 5.5 routing and filtering header images matching ipahal_*_generate_empty_img. */
static uint32_t
ipa_hw_build_empty_rt_img(uint8_t *dst, size_t cap)
{
	const uint32_t img_bytes = IPA_MEM55_RT_NUM_INDEX * 8u;
	const uint64_t entry = IPA_MEM55_EMPTY_LCL_TBL_ADDR;

	if (dst == NULL || cap < img_bytes) {
		return 0;
	}
	for (unsigned i = 0; i < IPA_MEM55_RT_NUM_INDEX; i++) {
		memcpy(dst + i * 8u, &entry, 8u);
	}
	return img_bytes;
}

static uint32_t
ipa_hw_build_empty_flt_img(uint8_t *dst, size_t cap)
{
	const uint32_t img_bytes = (1u + IPA_MEM55_EP_FLT_NUM) * 8u;
	const uint64_t bmap = IPA_MEM55_EP_FLT_BITMAP;
	const uint64_t entry = IPA_MEM55_EMPTY_LCL_TBL_ADDR;

	if (dst == NULL || cap < img_bytes) {
		return 0;
	}
	memcpy(dst, &bmap, 8u);
	for (unsigned i = 0; i < IPA_MEM55_EP_FLT_NUM; i++) {
		memcpy(dst + (1u + i) * 8u, &entry, 8u);
	}
	return img_bytes;
}

/* Immediate command payload packers matching ipam.ko ipa_imm_cmd_construct_*. */
static size_t
ipa_hw_pack_imm_hdr_init_local(uint8_t out[16], uint64_t sys_pa, uint16_t size, uint16_t sram_addr)
{
	if (size >= 0x1000u) {
		return 0;
	}
	uint64_t w1 = ((uint64_t)size & 0xfffULL) | ((uint64_t)sram_addr << 12);
	memcpy(out + 0, &sys_pa, 8u);
	memcpy(out + 8, &w1, 8u);
	return 16u;
}

static size_t
ipa_hw_pack_imm_dma_shared_mem(uint8_t out[16], uint64_t sys_pa, uint16_t size, uint16_t sram_addr)
{
	uint64_t w0 = ((uint64_t)size << 16) | ((uint64_t)sram_addr << 32);
	memcpy(out + 0, &w0, 8u);
	memcpy(out + 8, &sys_pa, 8u);
	return 16u;
}

static size_t
ipa_hw_pack_imm_fltrt_init(uint8_t out[24], uint64_t hash_pa, uint16_t hash_sz, uint16_t hash_lcl,
    uint64_t nhash_pa, uint16_t nhash_sz, uint16_t nhash_lcl)
{
	if (hash_sz >= 0x1000u || nhash_sz >= 0x1000u) {
		return 0;
	}
	uint64_t w1 = ((uint64_t)hash_sz & 0xfffULL) |
	    ((uint64_t)hash_lcl << 12) |
	    (((uint64_t)nhash_sz & 0xfffULL) << 28) |
	    ((uint64_t)nhash_lcl << 40);
	memcpy(out + 0, &hash_pa, 8u);
	memcpy(out + 8, &w1, 8u);
	memcpy(out + 16, &nhash_pa, 8u);
	return 24u;
}

static void
ipa_hw_encode_imm_tre(uint8_t tre[16], uint64_t pyld_pa, uint16_t opcode)
{
	uint16_t flags = IPA_GSI_TRE_FLAGS_IMM;

	memset(tre, 0, 16u);
	memcpy(tre + 0, &pyld_pa, 8u);
	memcpy(tre + 8, &opcode, 2u);
	memcpy(tre + 12, &flags, 2u);
	tre[14] = IPA_GSI_RE_IMMD_CMD;
}

/*
 * Initialize the first 2 KiB of SMEM_IPA_FILTER_TABLE for IPA_PLAT_TYPE_MSM (1), matching K90
 * ipam.ko ipa3_peripheral_stats_init() byte-for-byte.
 */
static int
ipa_hw_init_msm_peripheral_stats(uint8_t *buf, size_t cap)
{
	static const uint16_t tlvs[][2] = {
		{  1u, 4u }, {  2u, 4u }, {  7u, 4u }, {  8u, 4u },
		{  9u, 4u }, { 10u, 4u }, { 11u, 4u }, { 12u, 4u },
		{ 13u, 4u }, { 17u, 4u }, { 19u, 4u },
	};

	if (buf == NULL || cap < IPA_PER_STATS_SMEM_SIZE) {
		return EINVAL;
	}
	memset(buf, 0, IPA_PER_STATS_SMEM_SIZE);
	uint16_t count = 12u;
	uint32_t head_ver = 0x00040000u;
	memcpy(buf + 0x04u, &count, 2u);
	memcpy(buf + 0x08u, &head_ver, 4u);
	uint32_t off = 0x10u;
	for (unsigned i = 0; i < sizeof(tlvs) / sizeof(tlvs[0]); i++) {
		uint32_t hdr = (uint32_t)tlvs[i][0] | ((uint32_t)tlvs[i][1] << 16);
		memcpy(buf + off, &hdr, 4u);
		off += 4u + tlvs[i][1];
	}
	return 0;
}

#endif /* _ANNIBALE_IPA_HW_INC_ */
