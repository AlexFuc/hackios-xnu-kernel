#ifndef _ANNIBALE_IPA_EP_INC_
#define _ANNIBALE_IPA_EP_INC_

/*
 * IPA 5.5 endpoint init register layer. Offsets and field layouts are the IPA_HW_v5_5 entries of the
 * vendor ipahal register table (drivers/platform/msm/ipa/ipa_v3/ipahal/ipahal_reg.c,
 * LA.VENDOR.15.4.0.r1-15000-pakala.0): per-endpoint block base 0x1000, stride 0x80, n = 0..30.
 * Field packing follows ipareg_construct_endp_init_{ctrl,mode,hdr,hdr_ext,aggr}_n_* and the masks in
 * ipahal_reg_i.h; IPA_SETFIELD_IN_REG ORs (val << shift) & mask into a zeroed word.
 *
 * This file is the register mechanics only: it packs a caller-supplied endpoint configuration and
 * writes it. The configuration values that steer WAN packets (mode destination, QMAP header format,
 * aggregation limits, routing/filter tables) come from the modem IPA-QMI handshake and the confirmed
 * RX format, and the IPA register base (ipa_mem_base + ipa_reg_base_ofst) is a device-confirmation
 * item distinct from the GSI base. The rd/wr ops are injected so the packing is host-testable now;
 * the device op stays gated until those contracts are confirmed (see annibale_ipa_data.inc).
 */

#define IPA_EP_CTRL(n)              (0x1000u + 0x80u * (n))
#define IPA_EP_CTRL_SCND(n)         (0x1004u + 0x80u * (n))
#define IPA_EP_CFG(n)               (0x1008u + 0x80u * (n))
#define IPA_EP_HDR(n)               (0x1010u + 0x80u * (n))
#define IPA_EP_HDR_EXT(n)           (0x1014u + 0x80u * (n))
#define IPA_EP_HDR_METADATA_MASK(n) (0x1018u + 0x80u * (n))
#define IPA_EP_HDR_METADATA(n)      (0x101cu + 0x80u * (n))
#define IPA_EP_MODE(n)              (0x1020u + 0x80u * (n))
#define IPA_EP_AGGR(n)              (0x1024u + 0x80u * (n))
#define IPA_EP_HOL_BLOCK_EN(n)      (0x102cu + 0x80u * (n))
#define IPA_EP_HOL_BLOCK_TIMER(n)   (0x1030u + 0x80u * (n))
#define IPA_EP_RSRC_GRP(n)          (0x1038u + 0x80u * (n))
#define IPA_EP_SEQ(n)               (0x103cu + 0x80u * (n))
#define IPA_EP_STATUS(n)            (0x1040u + 0x80u * (n))
#define IPA_EP_PROD_CFG(n)          (0x106cu + 0x80u * (n))
#define IPA_EP_MAX                  31u     /* IPAHAL reg table n_max = 30, count 31 */
#define IPA_EP_CONS_MIN             16u     /* IPA_HW_v5_5 producer pipes 0..15, consumer pipes 16..30 */

/* WAN endpoint mapping: P13 §6, ipa_utils.c ipa3_ep_mapping[IPA_HW_v5_5 row 22]. */
#define IPA_EP_WAN_TX               2u      /* APPS_WAN_PROD,      GSI ch 11, EE 0 */
#define IPA_EP_WAN_RX               24u     /* APPS_WAN_CONS,      GSI ch 1,  EE 0 */
#define IPA_EP_WAN_COAL_RX          23u     /* APPS_WAN_COAL_CONS, GSI ch 4,  EE 0 */
#define IPA_EP_CMD_TX               14u     /* APPS_CMD_PROD,      GSI ch 12, EE 0 */
#define IPA_EP_LAN_RX               17u     /* APPS_LAN_CONS,      GSI ch 14, EE 0 */
#define IPA_EP_Q6_WAN_CONS          22u     /* Q6_WAN_CONS,        GSI ch 7,  EE Q6 */

/* Endpoint mode and aggregation enums (ipahal.h: 0=BASIC, 1=HDLC_FRAMING, 2=HDLC_DEFRAMING, 3=DMA). */
#define IPA_EP_MODE_BASIC           0u
#define IPA_EP_MODE_DMA             3u
#define IPA_EP_RSRC_GRP_BMSK        0x7u
#define IPA_EP_SEQ_DMA_ONLY         0x0u
#define IPA_EP_SEQ_2ND_PKT_NO_DEC_UCP 0x4u
#define IPA_EP_SEQ_MAX_EP           10u
#define IPA_EP_PROD_CFG_MIN_EP      13u
#define IPA_EP_PROD_CFG_TX_SEL_DL   0x1u
#define IPA_EP_AGGR_DISABLED        0u
#define IPA_EP_AGGR_ENABLE          1u
#define IPA_EP_AGGR_DEAGGR          2u
#define IPA_EP_AGGR_TYPE_GENERIC    1u
#define IPA_EP_AGGR_TYPE_QCMAP      5u
#define IPA_EP_CS_OFFLOAD_NONE      0u
#define IPA_EP_CS_OFFLOAD_UL        1u
#define IPA_EP_CS_OFFLOAD_DL_QMAP   3u
#define IPA_EP_STATUS_EN_BMSK       0x1u
#define IPA_EP_STATUS_ENDP_SHFT     1u
#define IPA_EP_STATUS_ENDP_BMSK     0x1feu
#define IPA_EP_STATUS_PKT_SUPPRESS_BMSK 0x200u
#define IPA_EP_CFG_CS_EN_SHFT       1u
#define IPA_EP_CFG_CS_EN_BMSK       0x6u
#define IPA_EP_CFG_CS_META_SHFT     3u
#define IPA_EP_CFG_CS_META_BMSK     0x78u

/* CTRL_n: ENDP_DELAY bit 1 (0 = run, 1 = delayed). ENDP_SUSPEND is not used by this path. */
#define IPA_EP_CTRL_DELAY_BMSK      0x2u
#define IPA_EP_CTRL_DELAY_SHFT      1u
/* MODE_n (v5_0 construct): mode bits 2:0, destination pipe index bits 11:4. */
#define IPA_EP_MODE_MODE_BMSK       0x7u
#define IPA_EP_MODE_MODE_SHFT       0u
#define IPA_EP_MODE_DST_BMSK        0xff0u
#define IPA_EP_MODE_DST_SHFT        4u
/* HDR_n (v4_5 masks): hdr_len and hdr_ofst_metadata each split into a 6-bit LSB and 2-bit MSB. */
#define IPA_EP_HDR_LEN_BMSK         0x3fu
#define IPA_EP_HDR_LEN_SHFT         0u
#define IPA_EP_HDR_LEN_MSB_BMSK     0x30000000u
#define IPA_EP_HDR_LEN_MSB_SHFT     28u
#define IPA_EP_HDR_META_VALID_BMSK  0x40u
#define IPA_EP_HDR_META_VALID_SHFT  6u
#define IPA_EP_HDR_META_BMSK        0x1f80u
#define IPA_EP_HDR_META_SHFT        7u
#define IPA_EP_HDR_META_MSB_BMSK    0xc0000000u
#define IPA_EP_HDR_META_MSB_SHFT    30u
#define IPA_EP_HDR_CONST_LEN_BMSK   0x7e000u
#define IPA_EP_HDR_CONST_LEN_SHFT   13u
#define IPA_EP_HDR_PKT_VALID_BMSK   0x80000u
#define IPA_EP_HDR_PKT_VALID_SHFT   19u
#define IPA_EP_HDR_PKT_BMSK         0x3f00000u
#define IPA_EP_HDR_PKT_SHFT         20u
#define IPA_EP_HDR_INC_DEAGG_BMSK   0x8000000u
#define IPA_EP_HDR_INC_DEAGG_SHFT   27u
/* AGGR_n (v4_5 masks + v5_5 coal_l2). */
#define IPA_EP_AGGR_EN_BMSK         0x3u
#define IPA_EP_AGGR_EN_SHFT         0u
#define IPA_EP_AGGR_TYPE_BMSK       0x1cu
#define IPA_EP_AGGR_TYPE_SHFT       2u
#define IPA_EP_AGGR_BYTE_BMSK       0x7e0u
#define IPA_EP_AGGR_BYTE_SHFT       5u
#define IPA_EP_AGGR_TIME_BMSK       0x1f000u
#define IPA_EP_AGGR_TIME_SHFT       12u
#define IPA_EP_AGGR_PKT_BMSK        0x7e0000u
#define IPA_EP_AGGR_PKT_SHFT        17u
#define IPA_EP_AGGR_SW_EOF_BMSK     0x800000u
#define IPA_EP_AGGR_SW_EOF_SHFT     23u
#define IPA_EP_AGGR_FORCE_BMSK      0x1000000u
#define IPA_EP_AGGR_FORCE_SHFT      24u
#define IPA_EP_AGGR_HARD_BYTE_BMSK  0x4000000u
#define IPA_EP_AGGR_HARD_BYTE_SHFT  26u
#define IPA_EP_AGGR_GRAN_BMSK       0x8000000u
#define IPA_EP_AGGR_GRAN_SHFT       27u
#define IPA_EP_AGGR_COAL_L2_BMSK    0x10000000u
#define IPA_EP_AGGR_COAL_L2_SHFT    28u

#define IPA_EP_SET(val, field, shft, bmsk) ((uint32_t)(val) | (((uint32_t)(field) << (shft)) & (bmsk)))

struct ipa_ep_ops {
	uint32_t (*rd)(uint32_t off);
	void (*wr)(uint32_t off, uint32_t val);
};

struct ipa_ep_hdr_cfg {
	uint16_t hdr_len;                 /* total header length, 8-bit split 6+2 */
	uint16_t hdr_ofst_metadata;       /* metadata offset in header, 8-bit split 6+2 */
	uint8_t hdr_additional_const_len;
	uint8_t hdr_ofst_pkt_size;
	bool hdr_ofst_metadata_valid;
	bool hdr_ofst_pkt_size_valid;
	bool hdr_len_inc_deagg_hdr;
};

struct ipa_ep_hdr_ext_cfg {
	uint8_t len_or_pad_offset;
	uint8_t pad_to_alignment;
	uint8_t bytes_to_remove;
	bool little_endian;
	bool len_or_pad_valid;
	bool total_len;                   /* false: field holds padding length */
	bool payload_len_inc_padding;
	bool bytes_to_remove_valid;
};

struct ipa_ep_aggr_cfg {
	uint8_t aggr_en;                  /* 0 disabled, 1 enabled, 2 bypass */
	uint8_t aggr_type;
	uint8_t byte_limit;
	uint8_t time_limit;
	uint8_t pkt_limit;
	bool sw_eof_active;
	bool force_close;
	bool hard_byte_limit_en;
	bool gran_sel;
	bool coal_l2;
};

struct ipa_ep_cfg {
	unsigned ep;
	uint8_t mode;
	uint8_t dst_pipe;
	struct ipa_ep_hdr_cfg hdr;
	struct ipa_ep_hdr_ext_cfg hdr_ext;
	uint32_t hdr_metadata;
	uint32_t hdr_metadata_mask;
	struct ipa_ep_aggr_cfg aggr;
	uint8_t cs_offload_en;
	uint8_t cs_metadata_hdr_offset;
	uint8_t rsrc_grp;
	uint8_t status_ep;
	uint32_t seq_type;
	uint32_t prod_cfg;
	bool cfg_valid;
	bool rsrc_grp_valid;
	bool seq_valid;
	bool prod_cfg_valid;
	bool status_valid;
	bool status_en;
	bool status_pkt_suppress;
	bool holb_valid;
	bool holb_drop_en;
	bool enable;                      /* true: CTRL delay 0 (run); false: delay 1 */
};

static uint32_t
ipa_ep_mode_val(uint8_t mode, uint8_t dst_pipe)
{
	uint32_t v = 0;
	v = IPA_EP_SET(v, mode, IPA_EP_MODE_MODE_SHFT, IPA_EP_MODE_MODE_BMSK);
	v = IPA_EP_SET(v, dst_pipe, IPA_EP_MODE_DST_SHFT, IPA_EP_MODE_DST_BMSK);
	return v;
}

static uint32_t
ipa_ep_hdr_val(const struct ipa_ep_hdr_cfg *h)
{
	uint32_t v = 0;
	v = IPA_EP_SET(v, h->hdr_len & 0x3fu, IPA_EP_HDR_LEN_SHFT, IPA_EP_HDR_LEN_BMSK);
	v = IPA_EP_SET(v, h->hdr_len >> 6, IPA_EP_HDR_LEN_MSB_SHFT, IPA_EP_HDR_LEN_MSB_BMSK);
	v = IPA_EP_SET(v, h->hdr_ofst_metadata_valid, IPA_EP_HDR_META_VALID_SHFT, IPA_EP_HDR_META_VALID_BMSK);
	v = IPA_EP_SET(v, h->hdr_ofst_metadata & 0x3fu, IPA_EP_HDR_META_SHFT, IPA_EP_HDR_META_BMSK);
	v = IPA_EP_SET(v, h->hdr_ofst_metadata >> 6, IPA_EP_HDR_META_MSB_SHFT, IPA_EP_HDR_META_MSB_BMSK);
	v = IPA_EP_SET(v, h->hdr_additional_const_len, IPA_EP_HDR_CONST_LEN_SHFT, IPA_EP_HDR_CONST_LEN_BMSK);
	v = IPA_EP_SET(v, h->hdr_ofst_pkt_size_valid, IPA_EP_HDR_PKT_VALID_SHFT, IPA_EP_HDR_PKT_VALID_BMSK);
	v = IPA_EP_SET(v, h->hdr_ofst_pkt_size, IPA_EP_HDR_PKT_SHFT, IPA_EP_HDR_PKT_BMSK);
	v = IPA_EP_SET(v, h->hdr_len_inc_deagg_hdr, IPA_EP_HDR_INC_DEAGG_SHFT, IPA_EP_HDR_INC_DEAGG_BMSK);
	return v;
}

static uint32_t
ipa_ep_hdr_ext_val(const struct ipa_ep_hdr_cfg *h, const struct ipa_ep_hdr_ext_cfg *ext)
{
	/* IPA 5.5 uses the v5.0 layout; HDR carries the low six bits of each split field. */
	return (uint32_t)!ext->little_endian |
	       (uint32_t)ext->len_or_pad_valid << 1 |
	       (uint32_t)ext->total_len << 2 |
	       (uint32_t)ext->payload_len_inc_padding << 3 |
	       (uint32_t)(ext->len_or_pad_offset & 0x3fu) << 4 |
	       (uint32_t)(ext->pad_to_alignment & 0xfu) << 10 |
	       (uint32_t)(ext->len_or_pad_offset >> 6) << 16 |
	       (uint32_t)(h->hdr_ofst_pkt_size >> 6) << 18 |
	       (uint32_t)(h->hdr_additional_const_len >> 6) << 20 |
	       (uint32_t)ext->bytes_to_remove_valid << 22 |
	       (uint32_t)ext->bytes_to_remove << 24;
}

static uint32_t
ipa_ep_aggr_val(const struct ipa_ep_aggr_cfg *a)
{
	const uint32_t max_bytes = IPA_EP_AGGR_BYTE_BMSK >> IPA_EP_AGGR_BYTE_SHFT;
	const uint32_t max_pkts = IPA_EP_AGGR_PKT_BMSK >> IPA_EP_AGGR_PKT_SHFT;
	uint32_t bytes = a->byte_limit > max_bytes ? max_bytes : a->byte_limit;
	uint32_t pkts = a->pkt_limit > max_pkts ? max_pkts : a->pkt_limit;
	uint32_t v = 0;
	v = IPA_EP_SET(v, a->aggr_en, IPA_EP_AGGR_EN_SHFT, IPA_EP_AGGR_EN_BMSK);
	v = IPA_EP_SET(v, a->aggr_type, IPA_EP_AGGR_TYPE_SHFT, IPA_EP_AGGR_TYPE_BMSK);
	v = IPA_EP_SET(v, bytes, IPA_EP_AGGR_BYTE_SHFT, IPA_EP_AGGR_BYTE_BMSK);
	v = IPA_EP_SET(v, a->time_limit, IPA_EP_AGGR_TIME_SHFT, IPA_EP_AGGR_TIME_BMSK);
	v = IPA_EP_SET(v, pkts, IPA_EP_AGGR_PKT_SHFT, IPA_EP_AGGR_PKT_BMSK);
	v = IPA_EP_SET(v, a->sw_eof_active, IPA_EP_AGGR_SW_EOF_SHFT, IPA_EP_AGGR_SW_EOF_BMSK);
	v = IPA_EP_SET(v, a->force_close, IPA_EP_AGGR_FORCE_SHFT, IPA_EP_AGGR_FORCE_BMSK);
	v = IPA_EP_SET(v, a->hard_byte_limit_en, IPA_EP_AGGR_HARD_BYTE_SHFT, IPA_EP_AGGR_HARD_BYTE_BMSK);
	v = IPA_EP_SET(v, a->gran_sel, IPA_EP_AGGR_GRAN_SHFT, IPA_EP_AGGR_GRAN_BMSK);
	v = IPA_EP_SET(v, a->coal_l2, IPA_EP_AGGR_COAL_L2_SHFT, IPA_EP_AGGR_COAL_L2_BMSK);
	return v;
}

/*
 * Program one endpoint while held, then release CTRL last. Returns 0 on success or EINVAL for
 * missing ops or an invalid endpoint. The caller supplies the negotiated format.
 */
static int
ipa_ep_apply(const struct ipa_ep_ops *ops, const struct ipa_ep_cfg *cfg)
{
	if (ops == NULL || ops->wr == NULL || cfg == NULL || cfg->ep >= IPA_EP_MAX) {
		return EINVAL;
	}
	unsigned n = cfg->ep;
	ops->wr(IPA_EP_CTRL(n), IPA_EP_CTRL_DELAY_BMSK);   /* hold while configuring */
	if (cfg->cfg_valid) {
		uint32_t cfg_v = IPA_EP_SET(0u, cfg->cs_offload_en,
		    IPA_EP_CFG_CS_EN_SHFT, IPA_EP_CFG_CS_EN_BMSK);
		cfg_v = IPA_EP_SET(cfg_v, cfg->cs_metadata_hdr_offset,
		    IPA_EP_CFG_CS_META_SHFT, IPA_EP_CFG_CS_META_BMSK);
		ops->wr(IPA_EP_CFG(n), cfg_v);
	}
	/* MODE_n and HDR_METADATA_n exist on producer pipes (0..15) in IPA 5.5, or when legacy callers omit status_valid. */
	if (n < IPA_EP_CONS_MIN || !cfg->status_valid) {
		ops->wr(IPA_EP_MODE(n), ipa_ep_mode_val(cfg->mode, cfg->dst_pipe));
	}
	ops->wr(IPA_EP_HDR(n), ipa_ep_hdr_val(&cfg->hdr));
	ops->wr(IPA_EP_HDR_EXT(n), ipa_ep_hdr_ext_val(&cfg->hdr, &cfg->hdr_ext));
	if (n >= IPA_EP_CONS_MIN || !cfg->status_valid) {
		ops->wr(IPA_EP_HDR_METADATA_MASK(n), cfg->hdr_metadata_mask);
	}
	if (n < IPA_EP_CONS_MIN || !cfg->status_valid) {
		ops->wr(IPA_EP_HDR_METADATA(n), cfg->hdr_metadata);
	}
	ops->wr(IPA_EP_AGGR(n), ipa_ep_aggr_val(&cfg->aggr));
	if (cfg->holb_valid && n >= IPA_EP_CONS_MIN) {
		ops->wr(IPA_EP_HOL_BLOCK_EN(n), cfg->holb_drop_en ? 1u : 0u);
	}
	if (cfg->rsrc_grp_valid) {
		ops->wr(IPA_EP_RSRC_GRP(n), (uint32_t)cfg->rsrc_grp & IPA_EP_RSRC_GRP_BMSK);
	}
	if (cfg->seq_valid && n <= IPA_EP_SEQ_MAX_EP) {
		ops->wr(IPA_EP_SEQ(n), cfg->seq_type);
	}
	if (cfg->prod_cfg_valid && n >= IPA_EP_PROD_CFG_MIN_EP) {
		ops->wr(IPA_EP_PROD_CFG(n), cfg->prod_cfg);
	}
	if (cfg->status_valid) {
		uint32_t st_v = cfg->status_en ? IPA_EP_STATUS_EN_BMSK : 0u;
		st_v = IPA_EP_SET(st_v, cfg->status_ep,
		    IPA_EP_STATUS_ENDP_SHFT, IPA_EP_STATUS_ENDP_BMSK);
		if (cfg->status_pkt_suppress) {
			st_v |= IPA_EP_STATUS_PKT_SUPPRESS_BMSK;
		}
		ops->wr(IPA_EP_STATUS(n), st_v);
	}
	ops->wr(IPA_EP_CTRL(n), cfg->enable ? 0u : IPA_EP_CTRL_DELAY_BMSK);
	return 0;
}

static inline void
ipa_ep_hold(const struct ipa_ep_ops *ops, unsigned ep)
{
	if (ops != NULL && ops->wr != NULL && ep < IPA_EP_MAX) {
		ops->wr(IPA_EP_CTRL(ep), IPA_EP_CTRL_DELAY_BMSK);
	}
}

/* Enable immediate HOLB packet drop on a consumer pipe before stopping its GSI channel. */
static inline void
ipa_ep_holb_drop(const struct ipa_ep_ops *ops, unsigned ep)
{
	if (ops != NULL && ops->wr != NULL && ep >= IPA_EP_CONS_MIN && ep < IPA_EP_MAX) {
		ops->wr(IPA_EP_HOL_BLOCK_EN(ep), 0u);
		ops->wr(IPA_EP_HOL_BLOCK_TIMER(ep), 0u);
		ops->wr(IPA_EP_HOL_BLOCK_EN(ep), 1u);
		ops->wr(IPA_EP_HOL_BLOCK_EN(ep), 1u);
	}
}

/*
 * Build production WAN endpoint configs matching vendor rmnet_ipa.c (handle3_egress_format /
 * handle3_ingress_format) + ipa_dp.c (ipa3_assign_policy on IPA 5.5 with qcom,modem-cfg-emb-pipe-flt):
 *   - out[0]: APPS_WAN_PROD (ep 2), BASIC mode, QMAP header (4B v1 or 8B v5 csum), metadata@0,
 *             status_en=false (modem configures embedded pipe filtering on SM8750).
 *   - out[1]: APPS_WAN_CONS (ep 24), QMAP header (4B v1 or 8B v5 csum), metadata@1, pkt_size@2,
 *             metadata_mask=0xff000000, status_en=true (prepends 32B ipa_gen_pkt_status_hw_v5_5
 *             consumed by ipa_wan_rx_feed), HOLB drop disabled.
 * Returns EINVAL if ul_hdr_len or dl_hdr_len is neither 4 nor 8.
 */
static inline int
ipa_ep_build_wan_cfgs(struct ipa_ep_cfg out[2], uint8_t ul_hdr_len, uint8_t dl_hdr_len,
    bool ul_deaggr, uint8_t dl_agg_byte_kb, uint8_t dl_agg_pkt_limit)
{
	if (out == NULL || (ul_hdr_len != 4u && ul_hdr_len != 8u) ||
	    (dl_hdr_len != 4u && dl_hdr_len != 8u)) {
		return EINVAL;
	}
	bool ul_csum = ul_hdr_len == 8u;
	bool dl_csum = dl_hdr_len == 8u;
	bool dl_aggr = dl_agg_byte_kb != 0u || dl_agg_pkt_limit > 1u;

	out[0] = (struct ipa_ep_cfg){
		.ep = IPA_EP_WAN_TX,
		.mode = IPA_EP_MODE_BASIC,
		.dst_pipe = IPA_EP_WAN_TX,
		.hdr = {
			.hdr_len = ul_hdr_len,
			.hdr_ofst_metadata = 0u,
			.hdr_ofst_metadata_valid = true,
			.hdr_ofst_pkt_size = ul_deaggr ? 2u : 0u,
			.hdr_ofst_pkt_size_valid = ul_deaggr,
		},
		.hdr_ext = {
			.little_endian = false,
			.len_or_pad_valid = ul_deaggr,
			.total_len = false,
			.payload_len_inc_padding = ul_deaggr,
			.len_or_pad_offset = 0u,
			.pad_to_alignment = ul_deaggr ? 2u : 0u,
		},
		.aggr = {
			.aggr_en = ul_deaggr ? IPA_EP_AGGR_DEAGGR : IPA_EP_AGGR_DISABLED,
			.aggr_type = ul_deaggr ? IPA_EP_AGGR_TYPE_QCMAP : 0u,
		},
		.cs_offload_en = ul_csum ? IPA_EP_CS_OFFLOAD_UL : IPA_EP_CS_OFFLOAD_NONE,
		.cs_metadata_hdr_offset = ul_csum ? 1u : 0u,
		.rsrc_grp = 0u,
		.seq_type = IPA_EP_SEQ_2ND_PKT_NO_DEC_UCP,
		.cfg_valid = true,
		.rsrc_grp_valid = true,
		.seq_valid = true,
		.status_valid = true,
		.status_en = true,
		.status_ep = IPA_EP_Q6_WAN_CONS,
		.status_pkt_suppress = true,
		.enable = true,
	};

	out[1] = (struct ipa_ep_cfg){
		.ep = IPA_EP_WAN_RX,
		.mode = IPA_EP_MODE_BASIC,
		.dst_pipe = 0u,
		.hdr = {
			.hdr_len = dl_hdr_len,
			.hdr_ofst_metadata = 1u,
			.hdr_ofst_metadata_valid = true,
			.hdr_ofst_pkt_size = 2u,
			.hdr_ofst_pkt_size_valid = true,
		},
		.hdr_ext = {
			.little_endian = false,
			.len_or_pad_valid = true,
			.total_len = false,
			.payload_len_inc_padding = true,
			.len_or_pad_offset = 0u,
		},
		.hdr_metadata_mask = 0xff000000u,
		.aggr = {
			.aggr_en = dl_aggr ? IPA_EP_AGGR_ENABLE : IPA_EP_AGGR_DISABLED,
			.aggr_type = dl_aggr ? IPA_EP_AGGR_TYPE_GENERIC : 0u,
			.byte_limit = dl_agg_byte_kb,
			.pkt_limit = dl_agg_pkt_limit,
			/* Pulse gen 0 = 100 us (TIMERS_PULSE_GRAN_CFG_V55); 5 ticks = 500 us max hold. */
			.time_limit = dl_aggr ? 5u : 0u,
			.sw_eof_active = dl_aggr,
		},
		.cs_offload_en = dl_csum ? IPA_EP_CS_OFFLOAD_DL_QMAP : IPA_EP_CS_OFFLOAD_NONE,
		.rsrc_grp = 1u,
		.prod_cfg = IPA_EP_PROD_CFG_TX_SEL_DL,
		.cfg_valid = true,
		.rsrc_grp_valid = true,
		.prod_cfg_valid = true,
		.status_valid = true,
		.status_en = true,
		.status_ep = 0u,
		.holb_valid = true,
		.holb_drop_en = false,
		.enable = true,
	};
	return 0;
}

#endif /* _ANNIBALE_IPA_EP_INC_ */
