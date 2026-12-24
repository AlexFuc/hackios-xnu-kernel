/*
 * OnePlus 12 (waffle, SM8650) microphone hardware bring-up:
 * PRM votes, RPMh supplies, TLMM GPIO107 WCD9395 reset, LPI TLMM SWR pins,
 * VA/TX Macro clocks, SoundWire Master v2.1 (0x06D30000), WCD9395 codec init
 * + MICBIAS/ADC routing, and TX Macro decimator configuration.
 *
 * Included by annibale_waffle_mic.inc (which is included by annibale_mic.c).
 */

#define wsay(...) printf("wmic: " __VA_ARGS__)

/* ---- SM8650 (OnePlus 12 / waffle) Hardware Map (verified from live-dts.txt & stock .ko) -------- */

#define WAFFLE_TLMM_PHYS                0x0f100000UL
#define WAFFLE_TLMM_SIZE                0x00150000UL
#define WAFFLE_WCD_RST_PIN              107u            /* qcom,wcd-rst-gpio-node -> TLMM GPIO107 */
#define WAFFLE_SWR_WAKE_PIN             166u            /* qcom,chip-wakeup-reg 0x0f1a6008 */

#define WAFFLE_LPI_TLMM_PHYS            0x06e80000UL    /* lpi_pinctrl@6E80000 (23 GPIOs, stride 0x1000) */
#define WAFFLE_LPI_TLMM_SIZE            0x00018000UL

#define WAFFLE_VA_MUXSEL_PHYS           0x06e28000UL    /* qcom,va_mclk_mode_muxsel */
#define WAFFLE_VA_MUXSEL_SIZE           0x00001000UL

#define WAFFLE_VA_MACRO_PHYS            0x06d44000UL    /* va-macro@6D44000 */
#define WAFFLE_VA_MACRO_SIZE            0x00001000UL

#define WAFFLE_TX_MACRO_PHYS            0x06ae0000UL    /* tx-macro@6AE0000 */
#define WAFFLE_TX_MACRO_SIZE            0x00001000UL

#define WAFFLE_VA_SWRM_PHYS             0x06d30000UL    /* va_swr_master (swr2, HW ver 0x02010000) */
#define WAFFLE_VA_SWRM_SIZE             0x00008000UL

#define WAFFLE_WCD9395_TX_ID            0x000e01170223ULL /* wcd939x-tx-slave on va_swr_master */

/* PRM release opcodes (paired with annibale_mic.c request opcodes) */
#define PRM_CMD_RELEASE_HW_RSC          0x01001010u
#define PRM_CMD_RSP_RELEASE_HW_RSC      0x02001003u

/* VA Macro (0x06D44000) registers */
#define WVA_MCLK_CTRL                   0x000u
#define WVA_FS_CNT_CTRL                 0x004u
#define WVA_SWR_CLK_CTRL                0x008u
#define WVA_TOP_CFG0                    0x080u
#define WVA_SWR_MIC_SEL                 0x094u          /* bit 7: 0 = route SWR_MIC to TX macro */
#define WVA_CORE_ID_0                   0x0c0u
#define WVA_CORE_ID_1                   0x0c4u
#define WVA_SWR_MIC_CTL0                0x0d0u
#define WVA_SWR_MIC_CTL1                0x0d4u
#define WVA_SWR_MIC_CTL2                0x0d8u

/* TX Macro (0x06AE0000) registers */
#define WTX_MCLK_CTRL                   0x000u
#define WTX_FS_CNT_CTRL                 0x004u
#define WTX_ADC_MUX_CFG0(dec)           (0x100u + 8u * (dec))
#define WTX_ADC_MUX_CFG1(dec)           (0x104u + 8u * (dec))
#define WTX_PATH_CTL(dec)               (0x400u + 0x80u * (dec))
#define WTX_PATH_CFG0(dec)              (0x404u + 0x80u * (dec))
#define WTX_VOL_CTL(dec)                (0x40cu + 0x80u * (dec))
#define WTX_PATH_SEC2(dec)              (0x418u + 0x80u * (dec))

/* SoundWire Master v2.1 (0x06D30000, EE=1 => 0x40xx + 0x1000 = 0x50xx) */
#define WSWRM_COMP_HW_VERSION           0x0000u
#define WSWRM_COMP_CFG                  0x0004u
#define WSWRM_COMP_SW_RESET             0x0008u
#define WSWRM_COMP_STATUS               0x0014u
#define WSWRM_LINK_MANAGER_EE           0x0018u
#define WSWRM_CMD_FIFO_CFG              0x0314u
#define WSWRM_ENUMERATOR_CFG            0x0500u
#define WSWRM_SLAVE_DEV_ID_1(m)         (0x0530u + 8u * (m))
#define WSWRM_SLAVE_DEV_ID_2(m)         (0x0534u + 8u * (m))
#define WSWRM_MCP_FRAME_CTRL_BANK(b)    (0x101cu + 0x40u * (b))
#define WSWRM_MCP_BUS_CTRL              0x1044u
#define WSWRM_MCP_CFG                   0x1048u
#define WSWRM_MCP_STATUS                0x104cu
#define WSWRM_MCP_SLV_STATUS            0x1090u
#define WSWRM_DP_PORT_CTRL_BANK(p, b)   (0x1024u + 0x100u * (p) + 0x40u * (b))
#define WSWRM_DP_LANE_CTRL_BANK(p, b)   (0x1028u + 0x100u * (p) + 0x40u * (b))
#define WSWRM_DP_BLOCK_CTRL1(p)         (0x102cu + 0x100u * (p))
#define WSWRM_DP_BLOCK_CTRL2_BANK(p, b) (0x1030u + 0x100u * (p) + 0x40u * (b))
#define WSWRM_DP_HCTRL_BANK(p, b)       (0x1034u + 0x100u * (p) + 0x40u * (b))
#define WSWRM_DP_BLOCK_CTRL3_BANK(p, b) (0x1038u + 0x100u * (p) + 0x40u * (b))
#define WSWRM_DP_SAMPLECTRL2_BANK(p, b) (0x103cu + 0x100u * (p) + 0x40u * (b))
#define WSWRM_V2_IRQ_CPU_EN             0x5004u
#define WSWRM_V2_IRQ_CLEAR              0x5008u
#define WSWRM_V2_CMD_FIFO_WR            0x5020u
#define WSWRM_V2_CMD_FIFO_RD            0x5024u
#define WSWRM_V2_CMD_FIFO_RD_DATA       0x5040u
#define WSWRM_V2_CMD_FIFO_STATUS        0x5050u
#define WSWRM_V2_CLK_CTRL               0x5060u
#define WSWRM_IRQ_MASK                  0x001dfdfdU

/* SoundWire Slave SCP & DP registers (MIPI SDW 1.2 + WCD9395) */
#define WSWRS_SCP_INT_STAT1             0x0040u
#define WSWRS_SCP_CONTROL               0x0044u
#define WSWRS_SCP_CLK_BASE              0x004du
#define WSWRS_SCP_DEV_ID_0              0x0050u
#define WSWRS_SCP_DEV_ID_1              0x0051u
#define WSWRS_SCP_FRAME_CTRL_BANK(b)    (0x0060u + 0x10u * (b))
#define WSWRS_SCP_CLK_SCALE_BANK(b)     (0x0062u + 0x10u * (b))
#define WSWRS_SCP_HOST_CLK_DIV2_BANK(b) (0x00e0u + 0x10u * (b))
#define WSWRS_DP_INT_STAT(p)            (0x0100u + 0x100u * (p))
#define WSWRS_DP_PORT_CTRL(p)           (0x0102u + 0x100u * (p))
#define WSWRS_DP_BLOCK_CTRL1(p)         (0x0103u + 0x100u * (p))
#define WSWRS_DP_CH_EN_BANK(p, b)       (0x0120u + 0x100u * (p) + 0x10u * (b))
#define WSWRS_DP_SI_1_BANK(p, b)        (0x0122u + 0x100u * (p) + 0x10u * (b))
#define WSWRS_DP_SI_2_BANK(p, b)        (0x0123u + 0x100u * (p) + 0x10u * (b))
#define WSWRS_DP_OFF1_BANK(p, b)        (0x0124u + 0x100u * (p) + 0x10u * (b))
#define WSWRS_DP_OFF2_BANK(p, b)        (0x0125u + 0x100u * (p) + 0x10u * (b))
#define WSWRS_DP_LANE_BANK(p, b)        (0x0128u + 0x100u * (p) + 0x10u * (b))

/* WCD9395 Codec registers (verified from OnePlus 12 wcd939x_dlkm.ko) */
#define WCD9395_ANA_BIAS                0x3001u
#define WCD9395_ANA_TX_CH1              0x300eu         /* ADC1 gain [4:0] (0..20 dB) */
#define WCD9395_ANA_TX_CH2              0x300fu         /* ADC2 gain [4:0]; bit 6 = ADC1 HPF hold */
#define WCD9395_ANA_TX_CH3              0x3010u         /* ADC3 gain [4:0] */
#define WCD9395_ANA_TX_CH4              0x3011u         /* ADC4 gain [4:0]; bit 5 = ADC4 HPF hold */
#define WCD9395_ANA_MICB1               0x3022u         /* [5:0]=vout, [7:6]=0x40 enable */
#define WCD9395_ANA_MICB2               0x3023u
#define WCD9395_ANA_MICB3               0x3025u
#define WCD9395_ANA_MICB4               0x3026u
#define WCD9395_ANA_RX_SUPPLIES         0x3059u
#define WCD9395_MICB1_TEST_CTL_1        0x306bu
#define WCD9395_MICB1_TEST_CTL_2        0x306cu
#define WCD9395_MICB2_TEST_CTL_1        0x306eu
#define WCD9395_MICB2_TEST_CTL_2        0x306fu
#define WCD9395_MICB3_TEST_CTL_1        0x3071u
#define WCD9395_MICB3_TEST_CTL_2        0x3072u
#define WCD9395_MICB4_TEST_CTL_1        0x3074u
#define WCD9395_MICB4_TEST_CTL_2        0x3075u
#define WCD9395_TX_3_4_TEST_BLK_EN2     0x308fu
#define WCD9395_HPH_CLSH_CTL            0x30ceu
#define WCD9395_HPH_SURGE_EN            0x30e2u
#define WCD9395_VARIANT_ID              0x30efu
#define WCD9395_ANA_TX_CH1_2_MUX        0x3127u         /* [2:0]=ADC1 mux (1=CH1_AMIC1) */
#define WCD9395_ANA_TX_CH3_4_MUX        0x3128u         /* [5:3]=ADC4 mux (4<<3=0x20 CH4_AMIC5) */
#define WCD9395_HPH_RDAC_HD2_L          0x3140u
#define WCD9395_HPH_RDAC_HD2_R          0x3141u
#define WCD9395_TXFE_STG2MAIN_ULP       0x31dfu
#define WCD9395_TXFE_STG2CASC_ULP       0x31e1u
#define WCD9395_DIG_CHIP_ID0            0x3401u
#define WCD9395_DIG_CHIP_ID1            0x3402u
#define WCD9395_DIG_CHIP_ID2            0x3403u
#define WCD9395_DIG_CHIP_ID3            0x3404u
#define WCD9395_SWR_TX_CLK_RATE         0x3405u         /* [3:0] bank0, [7:4] bank1 (0=9.6M, 1=4.8M) */
#define WCD9395_CDC_ANA_CLK_CTL         0x3408u
#define WCD9395_CDC_DIG_CLK_CTL         0x3409u
#define WCD9395_CDC_TX_ANA_MODE_0_1     0x3410u         /* [3:0] TX0, [7:4] TX1 (0x05=ADC_LP) */
#define WCD9395_CDC_TX_ANA_MODE_2_3     0x3411u         /* [3:0] TX2, [7:4] TX3 (0x50=ADC_LP) */
#define WCD9395_CDC_ANA_TX_CLK_CTL      0x3417u
#define WCD9395_CDC_REQ_CTL             0x3457u
#define WCD9395_CDC_DMIC_CTL            0x345bu
#define WCD9395_INTR_LEVEL_0            0x3474u
#define WCD9395_EFUSE_REG               0x34c1u

/* OnePlus 12 DT: qcom,cdc-micbias1..4-mv = <0xa8c> = 2700 mV => (2700 - 1000) / 50 = 34 = 0x22 */
#define WCD9395_MICBIAS_VOUT_2700MV     0x22u

/* ---- Waffle Driver Configuration & State ------------------------------------------------------- */

struct wmic_route_cfg {
	const char *name;
	uint8_t     adc_idx;            /* 0 = ADC1 (AMIC1), 3 = ADC4 (AMIC5) */
	uint8_t     slave_dp;           /* 0 = DP1, 1 = DP2 (from qcom,tx_swr_ch_map) */
	uint8_t     slave_ch_mask;      /* 0x01 = CH1, 0x02 = CH2 */
	uint8_t     master_port;        /* 2 = SWRM_TX1 (1-based; port 1 is 0x2d SWRM_PCM_OUT) */
	uint8_t     master_ch_mask;     /* 0x01 = TX1_CH1 (0x2e), 0x08 = TX1_CH4 (0x31) */
	uint8_t     offset1;            /* qcom,swr-tx-port-params (4.8M): 0 (DP1), 1 (DP2) */
	uint8_t     lane_ctrl;          /* qcom,swr-tx-port-params (4.8M): 1 (DP1), 0 (DP2) */
	uint8_t     smic_sel;           /* TX SMIC MUX: 1 = SWR_MIC0 (TX1_CH1), 4 = SWR_MIC3 (TX1_CH4) */
	uint8_t     default_dec;        /* mixer_paths.xml: 2 (amic1), 3 (amic5) */
	uint16_t    micbias_reg;        /* WCD9395_ANA_MICB1 or WCD9395_ANA_MICB3 */
	uint16_t    mux_reg;            /* WCD9395_ANA_TX_CH1_2_MUX or CH3_4_MUX */
	uint8_t     mux_mask;
	uint8_t     mux_val;
	uint16_t    gain_reg;           /* WCD9395_ANA_TX_CH1 or CH4 */
	uint16_t    hpf_reg;            /* WCD9395_ANA_TX_CH2 or CH4 */
	uint8_t     hpf_bit;            /* 0x40 (ADC1) or 0x20 (ADC4) */
	uint16_t    mode_reg;           /* WCD9395_CDC_TX_ANA_MODE_0_1 or 2_3 */
	uint8_t     mode_mask;
	uint8_t     mode_val;           /* 0x05 (TX0 ADC_LP) or 0x50 (TX3 ADC_LP) */
	uint8_t     dig_clk_bit;        /* 0x10 (TX0) or 0x80 (TX3) */
};

static const struct wmic_route_cfg wmic_routes[4] = {
	{
		.name = "AMIC1/ADC1 (bottom main)",
		.adc_idx = 0u,
		.slave_dp = 0u,
		.slave_ch_mask = 0x01u,
		.master_port = 3u,      /* SWRM_TX2 (mixer_paths.xml amic1: ADC1 ChMap = SWRM_TX2_CH1) */
		.master_ch_mask = 0x01u,
		.offset1 = 0u,
		.lane_ctrl = 1u,
		.smic_sel = 5u,         /* SWR_MIC4 (mixer_paths.xml amic1: TX SMIC MUX2 = SWR_MIC4) */
		.default_dec = 2u,      /* main-mic-test -> TX DEC2 -> ch_mask 0x4 */
		.micbias_reg = WCD9395_ANA_MICB1,
		.mux_reg = WCD9395_ANA_TX_CH1_2_MUX,
		.mux_mask = 0x07u,
		.mux_val = 0x01u,       /* CH1_AMIC1 */
		.gain_reg = WCD9395_ANA_TX_CH1,
		.hpf_reg = WCD9395_ANA_TX_CH2,
		.hpf_bit = 0x40u,
		.mode_reg = WCD9395_CDC_TX_ANA_MODE_0_1,
		.mode_mask = 0x0fu,
		.mode_val = 0x03u,      /* ADC_NORMAL (matches 9.6 MHz PDM rate) */
		.dig_clk_bit = 0x10u,
	},
	{
		.name = "AMIC5/ADC4 (top secondary)",
		.adc_idx = 3u,
		.slave_dp = 1u,         /* DP2 (qcom,tx_swr_ch_map: 1 21 2 0 31) */
		.slave_ch_mask = 0x02u,
		.master_port = 4u,      /* SWRM_TX3 (mixer_paths.xml amic5: ADC4 ChMap = SWRM_TX3_CH2) */
		.master_ch_mask = 0x02u,
		.offset1 = 0u,          /* usecase 0 (9.6M): off1=0 lane=2; usecase 1 (4.8M): off1=1 lane=0 */
		.lane_ctrl = 2u,
		.smic_sel = 10u,        /* SWR_MIC9 (mixer_paths.xml amic5: TX SMIC MUX3 = SWR_MIC9) */
		.default_dec = 3u,      /* sec-mic-test -> TX DEC3 -> ch_mask 0x8 */
		.micbias_reg = WCD9395_ANA_MICB3,
		.mux_reg = WCD9395_ANA_TX_CH3_4_MUX,
		.mux_mask = 0x38u,
		.mux_val = 0x20u,       /* CH4_AMIC5 (4 << 3) */
		.gain_reg = WCD9395_ANA_TX_CH4,
		.hpf_reg = WCD9395_ANA_TX_CH4,
		.hpf_bit = 0x20u,
		.mode_reg = WCD9395_CDC_TX_ANA_MODE_2_3,
		.mode_mask = 0xf0u,
		.mode_val = 0x30u,      /* ADC_NORMAL */
		.dig_clk_bit = 0x80u,
	},
	{
		.name = "AMIC3/ADC3 (rear cam mic)",
		.adc_idx = 2u,
		.slave_dp = 1u,
		.slave_ch_mask = 0x01u,
		.master_port = 2u,
		.master_ch_mask = 0x04u,
		.offset1 = 1u,
		.lane_ctrl = 0u,
		.smic_sel = 3u,         /* SWR_MIC2 (SWRM_TX1_CH3 = Master Port 2, ch_mask 0x04) */
		.default_dec = 4u,      /* rear-mic -> TX DEC4 */
		.micbias_reg = WCD9395_ANA_MICB3,
		.mux_reg = WCD9395_ANA_TX_CH3_4_MUX,
		.mux_mask = 0x07u,
		.mux_val = 0x03u,       /* CH3_AMIC3 */
		.gain_reg = WCD9395_ANA_TX_CH3,
		.hpf_reg = WCD9395_ANA_TX_CH4,
		.hpf_bit = 0x40u,
		.mode_reg = WCD9395_CDC_TX_ANA_MODE_2_3,
		.mode_mask = 0x0fu,
		.mode_val = 0x03u,      /* ADC_NORMAL */
		.dig_clk_bit = 0x40u,
	},
	{
		.name = "AMIC2/ADC2 (headset mic)",
		.adc_idx = 1u,
		.slave_dp = 0u,
		.slave_ch_mask = 0x02u,
		.master_port = 2u,
		.master_ch_mask = 0x02u,
		.offset1 = 0u,
		.lane_ctrl = 1u,
		.smic_sel = 2u,         /* SWR_MIC1 (SWRM_TX1_CH2 = Master Port 2, ch_mask 0x02) */
		.default_dec = 1u,      /* headset-mic -> TX DEC1 */
		.micbias_reg = WCD9395_ANA_MICB2,
		.mux_reg = WCD9395_ANA_TX_CH1_2_MUX,
		.mux_mask = 0x38u,
		.mux_val = 0x10u,       /* CH2_AMIC2 (2 << 3) */
		.gain_reg = WCD9395_ANA_TX_CH2,
		.hpf_reg = WCD9395_ANA_TX_CH2,
		.hpf_bit = 0x20u,
		.mode_reg = WCD9395_CDC_TX_ANA_MODE_0_1,
		.mode_mask = 0xf0u,
		.mode_val = 0x30u,      /* ADC_NORMAL */
		.dig_clk_bit = 0x20u,
	}
};

struct wmic_lpi_pin {
	uint8_t     pin;
	uint8_t     pull;               /* 0=disable, 2=bus-hold */
	const char *name;
};

static const struct wmic_lpi_pin wmic_swr_pins[4] = {
	{ 0u,  0u, "tx_swr_clk"   },
	{ 1u,  2u, "tx_swr_data0" },
	{ 2u,  2u, "tx_swr_data1" },
	{ 14u, 2u, "tx_swr_data2" },
};

static LCK_GRP_DECLARE(wmic_lck_grp, "waffle-mic");
static LCK_MTX_DECLARE(wmic_lock, &wmic_lck_grp);
static lck_spin_t *wmic_ring_lock;

/* Boot-arg knobs */
static uint32_t wmic_mode;              /* waffle_mic=0..4 (0=disabled) */
static uint32_t wmic_sel;               /* waffle_mic_sel=0..3 (0=AMIC1, 1=AMIC5, 2=AMIC3, 3=AMIC2) */
static uint32_t wmic_dec_override;      /* waffle_mic_dec=0..7 (0xffffffff=route default) */
static uint32_t wmic_gain = 12u;        /* waffle_mic_gain=0..20 dB (analog PGA, WCD9395 spec max) */
static int32_t  wmic_dgain_db = 10;     /* waffle_mic_dgain=-24..36 dB (TX_DEC digital; default +10 dB + 12 dB PGA = +22 dB after beamformer fix) */
static uint32_t wmic_clk_khz = 9600u;   /* waffle_mic_clk=9600|4800 */
static uint32_t wmic_si_override;       /* waffle_mic_si=0 (auto) or 1..255 */
static uint32_t wmic_lane_override = 0xffffffffu; /* waffle_mic_lane=0..7 (0xffffffff=route default) */
static uint32_t wmic_adcmode_override;  /* waffle_mic_adcmode=0 (route default) or 1..7 */
static uint32_t wmic_lpaif = 1u;        /* waffle_mic_lpaif=1 (RXTX) */
static uint32_t wmic_intf = 4u;         /* waffle_mic_intf=4 (TX_CDC_DMA_TX_3) */
static uint32_t wmic_pmode;             /* waffle_mic_pmode=0|2 */
static uint32_t wmic_secs = 5u;         /* waffle_mic_secs=5 (for waffle_mic=3) */
static uint32_t wmic_adc_on = 1u;       /* waffle_mic_adc=1 (0=silence control) */
static uint32_t wmic_norpmh;            /* waffle_mic_norpmh=0 */

/* MMIO mappings */
static vm_offset_t wmic_tlmm_va;
static vm_offset_t wmic_lpi_va;
static vm_offset_t wmic_muxsel_va;
static vm_offset_t wmic_va_macro_va;
static vm_offset_t wmic_tx_macro_va;
static vm_offset_t wmic_swrm_va;

/* Hardware state tracking for clean teardown */
static bool wmic_prm_lpass;
static bool wmic_prm_dcodec;
static bool wmic_prm_tx_clk;
static bool wmic_prm_va_clk;
static bool wmic_rpmh_up;
static bool wmic_pins_saved;
static uint32_t wmic_saved_lpi_cfg[4];
static uint32_t wmic_saved_lpi_io[4];
static bool wmic_rst_saved;
static uint32_t wmic_saved_rst_cfg;
static uint32_t wmic_saved_rst_io;
static bool wmic_clks_up;
static bool wmic_swrm_up;
static bool wmic_codec_up;
static bool wmic_dec_up;
static uint8_t wmic_dec_idx;
static uint8_t wmic_saved_hpf;
static uint32_t wmic_saved_va_mic[3];
static bool wmic_va_mic_saved;
static uint8_t wmic_codec_dev;
static uint8_t wmic_swr_cmd_id;
static uint8_t wmic_swr_rd_id;
static uint8_t wmic_active_bank;

/* ---- Low-level MMIO & Timing Helpers ---------------------------------------------------------- */

static inline uint32_t
wmic_rd32(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__builtin_arm_dsb(0xf);
	return v;
}

static inline void
wmic_wr32(vm_offset_t base, uint32_t off, uint32_t val)
{
	__builtin_arm_dsb(0xf);
	*(volatile uint32_t *)(base + off) = val;
	__builtin_arm_dsb(0xf);
}

static inline void
wmic_upd32(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t val)
{
	uint32_t cur = wmic_rd32(base, off);
	wmic_wr32(base, off, (cur & ~mask) | (val & mask));
}

static inline void
wmic_sleep_us(uint32_t us)
{
	delay_for_interval(us, NSEC_PER_USEC);
}

static inline void
wmic_sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static bool
wmic_map_mmio(void)
{
	if (wmic_tlmm_va == 0)     wmic_tlmm_va     = ml_io_map(WAFFLE_TLMM_PHYS, WAFFLE_TLMM_SIZE);
	if (wmic_lpi_va == 0)      wmic_lpi_va      = ml_io_map(WAFFLE_LPI_TLMM_PHYS, WAFFLE_LPI_TLMM_SIZE);
	if (wmic_muxsel_va == 0)   wmic_muxsel_va   = ml_io_map(WAFFLE_VA_MUXSEL_PHYS, WAFFLE_VA_MUXSEL_SIZE);
	if (wmic_va_macro_va == 0) wmic_va_macro_va = ml_io_map(WAFFLE_VA_MACRO_PHYS, WAFFLE_VA_MACRO_SIZE);
	if (wmic_tx_macro_va == 0) wmic_tx_macro_va = ml_io_map(WAFFLE_TX_MACRO_PHYS, WAFFLE_TX_MACRO_SIZE);
	if (wmic_swrm_va == 0)     wmic_swrm_va     = ml_io_map(WAFFLE_VA_SWRM_PHYS, WAFFLE_VA_SWRM_SIZE);
	if (wmic_tlmm_va == 0 || wmic_lpi_va == 0 || wmic_va_macro_va == 0 ||
	    wmic_tx_macro_va == 0 || wmic_swrm_va == 0) {
		wsay("MMIO mapping failed (tlmm=%d lpi=%d va=%d tx=%d swrm=%d)\n",
		    wmic_tlmm_va != 0, wmic_lpi_va != 0, wmic_va_macro_va != 0,
		    wmic_tx_macro_va != 0, wmic_swrm_va != 0);
		return false;
	}
	return true;
}

/* ---- LPASS PRM Request & Release (exact SM8650 audio_prm_dlkm.ko wire format) ------------------ */

static bool
wmic_prm_rel_core(uint32_t core_id, const char *descr)
{
	struct mic_pkt p;
	uint32_t rop = 0, rwords[4] = { 0 };

	mpkt_begin(&p, OUR_MIC_PORT, PRM_IID, PRM_CMD_RELEASE_HW_RSC);
	uint32_t cmd = mpkt_cmd_begin(&p);
	uint32_t at = mpkt_param_begin(&p, PRM_IID, PARAM_ID_RSC_HW_CORE);
	mpkt_put32(&p, core_id);
	mpkt_set32(&p, at + 8u, p.len - at - 16u);
	mpkt_cmd_end(&p, cmd);
	mpkt_finish(&p);
	(void)annibale_adsp_gpr_send(p.buf, p.len, 1500u, &rop, rwords, 4u);
	bool ok = (rop == PRM_CMD_RSP_RELEASE_HW_RSC && rwords[0] == 0u);
	if (!ok) {
		wsay("PRM %s -> rsp %#x w0=%#x\n", descr, rop, rwords[0]);
	}
	return ok;
}

static bool
wmic_prm_rel_clk(uint32_t clk_id, const char *descr)
{
	struct mic_pkt p;
	uint32_t rop = 0, rwords[4] = { 0 };

	/* audio_prm_set_lpass_clk_cfg(enable=0): 8-byte payload { num_clks=1, clk_id } */
	mpkt_begin(&p, OUR_MIC_PORT, PRM_IID, PRM_CMD_RELEASE_HW_RSC);
	uint32_t cmd = mpkt_cmd_begin(&p);
	uint32_t at = mpkt_param_begin(&p, PRM_IID, PARAM_ID_RSC_AUDIO_HW_CLK);
	mpkt_put32(&p, 1u);
	mpkt_put32(&p, clk_id);
	mpkt_set32(&p, at + 8u, p.len - at - 16u);
	mpkt_cmd_end(&p, cmd);
	mpkt_finish(&p);
	(void)annibale_adsp_gpr_send(p.buf, p.len, 1500u, &rop, rwords, 4u);
	bool ok = (rop == PRM_CMD_RSP_RELEASE_HW_RSC && rwords[0] == 0u);
	if (!ok) {
		wsay("PRM %s -> rsp %#x w0=%#x\n", descr, rop, rwords[0]);
	}
	return ok;
}

static bool
wmic_prm_on(void)
{
	if (!wmic_prm_lpass) {
		if (!mic_prm_vote_hw_core(Q6PRM_HW_CORE_ID_LPASS, "WMIC REQ LPASS CORE")) {
			wsay("[step 1 FAIL] PRM LPASS core vote failed\n");
			return false;
		}
		wmic_prm_lpass = true;
	}
	if (!wmic_prm_dcodec) {
		if (!mic_prm_vote_hw_core(Q6PRM_HW_CORE_ID_DCODEC, "WMIC REQ DCODEC CORE")) {
			wsay("[step 1 FAIL] PRM DCODEC core vote failed\n");
			return false;
		}
		wmic_prm_dcodec = true;
	}
	if (!wmic_prm_tx_clk) {
		if (!mic_prm_set_clk(Q6PRM_LPASS_CLK_ID_TX_MCLK, VA_MACRO_MCLK_HZ, "WMIC REQ TX MCLK")) {
			wsay("[step 1 FAIL] PRM TX_CORE_CLK (0x30c) vote failed\n");
			return false;
		}
		wmic_prm_tx_clk = true;
	}
	if (!wmic_prm_va_clk) {
		if (!mic_prm_set_clk(Q6PRM_LPASS_CLK_ID_VA_MCLK, VA_MACRO_MCLK_HZ, "WMIC REQ VA MCLK")) {
			wsay("[step 1 FAIL] PRM VA_CORE_CLK (0x307) vote failed\n");
			return false;
		}
		wmic_prm_va_clk = true;
	}
	wsay("[step 1 OK] PRM voted: LPASS=1 DCODEC=2 TX_MCLK(0x30c)=19.2M VA_MCLK(0x307)=19.2M\n");
	return true;
}

static void
wmic_prm_off(void)
{
	if (wmic_prm_va_clk) {
		(void)wmic_prm_rel_clk(Q6PRM_LPASS_CLK_ID_VA_MCLK, "WMIC REL VA MCLK");
		wmic_prm_va_clk = false;
	}
	if (wmic_prm_tx_clk) {
		(void)wmic_prm_rel_clk(Q6PRM_LPASS_CLK_ID_TX_MCLK, "WMIC REL TX MCLK");
		wmic_prm_tx_clk = false;
	}
	if (wmic_prm_dcodec) {
		(void)wmic_prm_rel_core(Q6PRM_HW_CORE_ID_DCODEC, "WMIC REL DCODEC CORE");
		wmic_prm_dcodec = false;
	}
	if (wmic_prm_lpass) {
		(void)wmic_prm_rel_core(Q6PRM_HW_CORE_ID_LPASS, "WMIC REL LPASS CORE");
		wmic_prm_lpass = false;
	}
}

/* ---- Stage 1: Safe Read-Only Hardware Dump ----------------------------------------------------- */

static void
wmic_probe_dump_mmio(void)
{
	uint32_t rst_cfg = wmic_rd32(wmic_tlmm_va, 0x1000u * WAFFLE_WCD_RST_PIN);
	uint32_t rst_io  = wmic_rd32(wmic_tlmm_va, 0x1000u * WAFFLE_WCD_RST_PIN + 4u);
	uint32_t wake_io = wmic_rd32(wmic_tlmm_va, 0x1000u * WAFFLE_SWR_WAKE_PIN + 8u);
	wsay("[probe] TLMM GPIO107 (WCD_RST): cfg=%#x io=%#x | GPIO166 wake=%#x\n",
	    rst_cfg, rst_io, wake_io);

	wsay("[probe] LPI TLMM (0x06e80000): p0=%#x/%#x p1=%#x/%#x p2=%#x/%#x p14=%#x/%#x\n",
	    wmic_rd32(wmic_lpi_va, 0x0000u), wmic_rd32(wmic_lpi_va, 0x0004u),
	    wmic_rd32(wmic_lpi_va, 0x1000u), wmic_rd32(wmic_lpi_va, 0x1004u),
	    wmic_rd32(wmic_lpi_va, 0x2000u), wmic_rd32(wmic_lpi_va, 0x2004u),
	    wmic_rd32(wmic_lpi_va, 0xe000u), wmic_rd32(wmic_lpi_va, 0xe004u));

	if (wmic_muxsel_va != 0) {
		wsay("[probe] VA_MCLK_MUXSEL (0x06e28000) = %#x\n", wmic_rd32(wmic_muxsel_va, 0u));
	}
	wsay("[probe] VA Macro (0x06d44000): mclk=%#x fs=%#x swr=%#x top=%#x sel94=%#x id=%#02x.%#02x micctl=%#x/%#x/%#x\n",
	    wmic_rd32(wmic_va_macro_va, WVA_MCLK_CTRL),
	    wmic_rd32(wmic_va_macro_va, WVA_FS_CNT_CTRL),
	    wmic_rd32(wmic_va_macro_va, WVA_SWR_CLK_CTRL),
	    wmic_rd32(wmic_va_macro_va, WVA_TOP_CFG0),
	    wmic_rd32(wmic_va_macro_va, WVA_SWR_MIC_SEL),
	    wmic_rd32(wmic_va_macro_va, WVA_CORE_ID_0) & 0xffu,
	    wmic_rd32(wmic_va_macro_va, WVA_CORE_ID_1) & 0xffu,
	    wmic_rd32(wmic_va_macro_va, WVA_SWR_MIC_CTL0),
	    wmic_rd32(wmic_va_macro_va, WVA_SWR_MIC_CTL1),
	    wmic_rd32(wmic_va_macro_va, WVA_SWR_MIC_CTL2));

	wsay("[probe] TX Macro (0x06ae0000): mclk=%#x fs=%#x mux0=%#x/%#x mux2=%#x/%#x dec0=%#x dec2=%#x\n",
	    wmic_rd32(wmic_tx_macro_va, WTX_MCLK_CTRL),
	    wmic_rd32(wmic_tx_macro_va, WTX_FS_CNT_CTRL),
	    wmic_rd32(wmic_tx_macro_va, WTX_ADC_MUX_CFG0(0)),
	    wmic_rd32(wmic_tx_macro_va, WTX_ADC_MUX_CFG1(0)),
	    wmic_rd32(wmic_tx_macro_va, WTX_ADC_MUX_CFG0(2)),
	    wmic_rd32(wmic_tx_macro_va, WTX_ADC_MUX_CFG1(2)),
	    wmic_rd32(wmic_tx_macro_va, WTX_PATH_CTL(0)),
	    wmic_rd32(wmic_tx_macro_va, WTX_PATH_CTL(2)));

	uint32_t ver = wmic_rd32(wmic_swrm_va, WSWRM_COMP_HW_VERSION);
	wsay("[probe] VA SWRM (0x06d30000): ver=%#08x cfg=%#x stat=%#x ee=%#x mcp=%#x slv=%#x fifo=%#x\n",
	    ver,
	    wmic_rd32(wmic_swrm_va, WSWRM_COMP_CFG),
	    wmic_rd32(wmic_swrm_va, WSWRM_COMP_STATUS),
	    wmic_rd32(wmic_swrm_va, WSWRM_LINK_MANAGER_EE),
	    wmic_rd32(wmic_swrm_va, WSWRM_MCP_STATUS),
	    wmic_rd32(wmic_swrm_va, WSWRM_MCP_SLV_STATUS),
	    wmic_rd32(wmic_swrm_va, WSWRM_V2_CMD_FIFO_STATUS));
}

/* ---- WCD9395 Supplies, Reset GPIO, LPI SWR Pins & Macro Clocks --------------------------------- */

static bool
wmic_rpmh_supplies_on(void)
{
	if (wmic_norpmh != 0u) {
		wsay("[step 2a] RPMh supplies skipped (waffle_mic_norpmh=1)\n");
		return true;
	}
	/* OnePlus 12 DT: ldob15=1.8V (rx/tx/buck), bobb1=3.296V (micbias), ldoc3=1.2V (px) */
	bool ok_b15 = annibale_rpmh_regulator("ldob15", 1800u, true, ANNIBALE_RPMH_MODE_HPM);
	bool ok_bob = annibale_rpmh_regulator("bobb1",  3296u, true, ANNIBALE_RPMH_MODE_HPM);
	bool ok_c3  = annibale_rpmh_regulator("ldoc3",  1200u, true, ANNIBALE_RPMH_MODE_HPM);
	wsay("[step 2a] RPMh supplies: ldob15(1.8V)=%d bobb1(3.296V)=%d ldoc3(1.2V)=%d\n",
	    ok_b15 ? 1 : 0, ok_bob ? 1 : 0, ok_c3 ? 1 : 0);
	if (!ok_b15 || !ok_bob || !ok_c3) {
		return false;
	}
	wmic_rpmh_up = true;
	wmic_sleep_ms(2u);
	return true;
}

static bool
wmic_pins_on(void)
{
	for (unsigned i = 0; i < 4u; i++) {
		uint32_t off = 0x1000u * wmic_swr_pins[i].pin;
		uint32_t old_cfg = wmic_rd32(wmic_lpi_va, off);
		uint32_t old_io  = wmic_rd32(wmic_lpi_va, off + 4u);
		if (!wmic_pins_saved) {
			wmic_saved_lpi_cfg[i] = old_cfg;
			wmic_saved_lpi_io[i]  = old_io;
		}
		/* SM8650 LPI TLMM: [1:0]=pull, [5:2]=func(1), [8:6]=drive(0=2mA), [9]=oe(0), [12:11]=slew(1) */
		uint32_t cfg = (old_cfg & ~0x1bffu) | (uint32_t)wmic_swr_pins[i].pull |
		    (1u << 2) | (1u << 11);
		wmic_wr32(wmic_lpi_va, off, cfg);
		wmic_wr32(wmic_lpi_va, off + 4u, old_io & ~2u);
	}
	wmic_pins_saved = true;
	wsay("[step 2b OK] LPI SWR pins 0/1/2/14 active (func1, 2mA, slew=1): %#x %#x %#x %#x\n",
	    wmic_rd32(wmic_lpi_va, 0x0000u), wmic_rd32(wmic_lpi_va, 0x1000u),
	    wmic_rd32(wmic_lpi_va, 0x2000u), wmic_rd32(wmic_lpi_va, 0xe000u));
	return true;
}

static void
wmic_pins_restore(void)
{
	if (!wmic_pins_saved || wmic_lpi_va == 0) {
		return;
	}
	for (unsigned i = 0; i < 4u; i++) {
		uint32_t off = 0x1000u * wmic_swr_pins[i].pin;
		wmic_wr32(wmic_lpi_va, off, wmic_saved_lpi_cfg[i]);
		wmic_wr32(wmic_lpi_va, off + 4u, wmic_saved_lpi_io[i]);
	}
	wmic_pins_saved = false;
}

static void
wmic_wcd_reset_pulse(void)
{
	uint32_t off = 0x1000u * WAFFLE_WCD_RST_PIN;
	uint32_t cur_cfg = wmic_rd32(wmic_tlmm_va, off);
	uint32_t cur_io  = wmic_rd32(wmic_tlmm_va, off + 4u);
	if (!wmic_rst_saved) {
		wmic_saved_rst_cfg = cur_cfg;
		wmic_saved_rst_io  = cur_io;
		wmic_rst_saved = true;
	}
	uint32_t hi_bits = (cur_cfg & (1u << 11)) ? (1u << 12) : 0u;
	/* Drive reset low (2 mA, OE=1, out=0) for 100 us (stock wcd939x_reset: 85 us) */
	uint32_t cfg_lo = (cur_cfg & ~0x3ffu) | (1u << 9) | hi_bits;
	wmic_wr32(wmic_tlmm_va, off + 4u, 0u);
	wmic_wr32(wmic_tlmm_va, off, cfg_lo);
	wmic_sleep_us(100u);
	/* Release reset high (6 mA = drive 2 << 6, OE=1, out=1), wait 6 ms (stock wcd939x_bind: 5 ms) */
	uint32_t cfg_hi = (cur_cfg & ~0x3ffu) | (1u << 9) | (2u << 6) | hi_bits;
	wmic_wr32(wmic_tlmm_va, off + 4u, 2u);
	wmic_wr32(wmic_tlmm_va, off, cfg_hi);
	wmic_sleep_ms(6u);
	wsay("[step 2c OK] WCD9395 GPIO107 reset pulsed low->high (cfg=%#x io=%#x)\n",
	    wmic_rd32(wmic_tlmm_va, off), wmic_rd32(wmic_tlmm_va, off + 4u));
}

static void
wmic_wcd_reset_restore(void)
{
	if (!wmic_rst_saved || wmic_tlmm_va == 0) {
		return;
	}
	uint32_t off = 0x1000u * WAFFLE_WCD_RST_PIN;
	wmic_wr32(wmic_tlmm_va, off + 4u, wmic_saved_rst_io);
	wmic_wr32(wmic_tlmm_va, off, wmic_saved_rst_cfg);
	wmic_rst_saved = false;
}

static bool
wmic_macro_clocks_on(void)
{
	/* qcom,fs-gen-sequence = <3000 1 1  3004 3 3  3004 3 1  3080 2 2> */
	wmic_upd32(wmic_va_macro_va, WVA_MCLK_CTRL, 0x01u, 0x01u);
	wmic_upd32(wmic_va_macro_va, WVA_FS_CNT_CTRL, 0x03u, 0x03u);
	wmic_upd32(wmic_va_macro_va, WVA_FS_CNT_CTRL, 0x03u, 0x01u);
	wmic_upd32(wmic_va_macro_va, WVA_TOP_CFG0, 0x02u, 0x02u);

	/* lpass_cdc_va_macro_tx_va_mclk_enable(): VA SWR clock reset pulse + enable (0x3008) */
	wmic_upd32(wmic_va_macro_va, WVA_SWR_CLK_CTRL, 0x02u, 0x02u);
	wmic_upd32(wmic_va_macro_va, WVA_SWR_CLK_CTRL, 0x01u, 0x01u);
	wmic_upd32(wmic_va_macro_va, WVA_SWR_CLK_CTRL, 0x02u, 0x00u);

	/* lpass_cdc_va_macro_init(): SWR_MIC_CTL0..2 clock dividers (0xee -> 0xcc) */
	if (!wmic_va_mic_saved) {
		wmic_saved_va_mic[0] = wmic_rd32(wmic_va_macro_va, WVA_SWR_MIC_CTL0);
		wmic_saved_va_mic[1] = wmic_rd32(wmic_va_macro_va, WVA_SWR_MIC_CTL1);
		wmic_saved_va_mic[2] = wmic_rd32(wmic_va_macro_va, WVA_SWR_MIC_CTL2);
		wmic_va_mic_saved = true;
	}
	wmic_upd32(wmic_va_macro_va, WVA_SWR_MIC_CTL0, 0xeeu, 0xccu);
	wmic_upd32(wmic_va_macro_va, WVA_SWR_MIC_CTL1, 0xeeu, 0xccu);
	wmic_upd32(wmic_va_macro_va, WVA_SWR_MIC_CTL2, 0xeeu, 0xccu);

	/* lpass_cdc_tx_macro_mclk_enable(): TX MCLK + FS_CNT */
	wmic_upd32(wmic_tx_macro_va, WTX_MCLK_CTRL, 0x01u, 0x01u);
	wmic_upd32(wmic_tx_macro_va, WTX_FS_CNT_CTRL, 0x01u, 0x01u);

	wmic_clks_up = true;
	wsay("[step 2d OK] VA fs-gen/SWR clk & TX MCLK on (va=%#x/%#x/%#x/%#x tx=%#x/%#x)\n",
	    wmic_rd32(wmic_va_macro_va, WVA_MCLK_CTRL),
	    wmic_rd32(wmic_va_macro_va, WVA_FS_CNT_CTRL),
	    wmic_rd32(wmic_va_macro_va, WVA_SWR_CLK_CTRL),
	    wmic_rd32(wmic_va_macro_va, WVA_TOP_CFG0),
	    wmic_rd32(wmic_tx_macro_va, WTX_MCLK_CTRL),
	    wmic_rd32(wmic_tx_macro_va, WTX_FS_CNT_CTRL));
	return true;
}

static void
wmic_macro_clocks_off(void)
{
	if (wmic_va_mic_saved && wmic_va_macro_va != 0) {
		wmic_wr32(wmic_va_macro_va, WVA_SWR_MIC_CTL0, wmic_saved_va_mic[0]);
		wmic_wr32(wmic_va_macro_va, WVA_SWR_MIC_CTL1, wmic_saved_va_mic[1]);
		wmic_wr32(wmic_va_macro_va, WVA_SWR_MIC_CTL2, wmic_saved_va_mic[2]);
		wmic_va_mic_saved = false;
	}
	if (!wmic_clks_up) {
		return;
	}
	if (wmic_tx_macro_va != 0) {
		wmic_upd32(wmic_tx_macro_va, WTX_FS_CNT_CTRL, 0x01u, 0x00u);
		wmic_upd32(wmic_tx_macro_va, WTX_MCLK_CTRL, 0x01u, 0x00u);
	}
	if (wmic_va_macro_va != 0) {
		wmic_upd32(wmic_va_macro_va, WVA_SWR_CLK_CTRL, 0x01u, 0x00u);
		wmic_upd32(wmic_va_macro_va, WVA_TOP_CFG0, 0x02u, 0x00u);
		wmic_upd32(wmic_va_macro_va, WVA_FS_CNT_CTRL, 0x03u, 0x00u);
		wmic_upd32(wmic_va_macro_va, WVA_MCLK_CTRL, 0x01u, 0x00u);
	}
	wmic_clks_up = false;
}

/* ---- SoundWire Master v2.1 (0x06D30000, EE=1) Transport & WCD9395 Access ----------------------- */

static uint8_t
wmic_next_cmd_id(void)
{
	uint8_t id = wmic_swr_cmd_id;
	wmic_swr_cmd_id = (wmic_swr_cmd_id >= 14u) ? 0u : (uint8_t)(wmic_swr_cmd_id + 1u);
	return id;
}

static bool
wmic_swr_write_raw(uint8_t dev, uint16_t reg, uint8_t val, uint8_t cmd_id)
{
	uint32_t cmd = (uint32_t)reg | ((uint32_t)cmd_id << 16) |
	    ((uint32_t)dev << 20) | ((uint32_t)val << 24);
	for (unsigned i = 0; i < 40u; i++) {
		uint32_t wr_cnt = (wmic_rd32(wmic_swrm_va, WSWRM_V2_CMD_FIFO_STATUS) >> 8) & 0x1fu;
		if (wr_cnt < 16u) {
			break;
		}
		wmic_sleep_us(250u);
	}
	wmic_wr32(wmic_swrm_va, WSWRM_V2_CMD_FIFO_WR, cmd);
	wmic_sleep_us(155u);
	return true;
}

static bool
wmic_swr_read(uint8_t dev, uint16_t reg, uint8_t *val_out)
{
	uint32_t answer = 0;
	wmic_swr_rd_id = (wmic_swr_rd_id >= 14u) ? 0u : (uint8_t)(wmic_swr_rd_id + 1u);
	uint32_t cmd = (uint32_t)reg | ((uint32_t)wmic_swr_rd_id << 16) |
	    ((uint32_t)dev << 20) | (1u << 24);
	wmic_wr32(wmic_swrm_va, WSWRM_V2_CMD_FIFO_RD, cmd);
	wmic_sleep_us(255u);

	for (unsigned tries = 0; tries < 6u; tries++) {
		for (unsigned i = 0; i < 20u; i++) {
			uint32_t rd_cnt = (wmic_rd32(wmic_swrm_va, WSWRM_V2_CMD_FIFO_STATUS) >> 16) & 0x1fu;
			if (rd_cnt != 0u) {
				break;
			}
			wmic_sleep_us(500u);
		}
		answer = wmic_rd32(wmic_swrm_va, WSWRM_V2_CMD_FIFO_RD_DATA);
		if (((answer >> 8) & 0xfu) == wmic_swr_rd_id) {
			if (val_out != NULL) {
				*val_out = (uint8_t)(answer & 0xffu);
			}
			return true;
		}
		wmic_sleep_us(500u);
	}
	wsay("SWR v2.1 read timeout dev=%u reg=%#06x (fifo=%#x last=%#x)\n",
	    dev, reg, wmic_rd32(wmic_swrm_va, WSWRM_V2_CMD_FIFO_STATUS), answer);
	return false;
}

static bool
wmic_codec_put(uint16_t reg, uint8_t val, uint8_t verify_mask)
{
	uint8_t back = 0;
	(void)wmic_swr_write_raw(wmic_codec_dev, reg, val, wmic_next_cmd_id());
	if (verify_mask == 0u) {
		return true;
	}
	if (!wmic_swr_read(wmic_codec_dev, reg, &back) ||
	    (back & verify_mask) != (val & verify_mask)) {
		wsay("WCD9395 reg %#06x <- %#04x verify failed (got %#04x mask %#04x)\n",
		    reg, val, back, verify_mask);
		return false;
	}
	return true;
}

static bool
wmic_codec_bits(uint16_t reg, uint8_t mask, uint8_t val)
{
	uint8_t cur = 0;
	if (!wmic_swr_read(wmic_codec_dev, reg, &cur)) {
		return false;
	}
	uint8_t next = (uint8_t)((cur & ~mask) | (val & mask));
	if (next == cur) {
		return true;
	}
	return wmic_codec_put(reg, next, mask);
}

static bool
wmic_swrm_on(void)
{
	uint32_t ver = wmic_rd32(wmic_swrm_va, WSWRM_COMP_HW_VERSION);
	wsay("[step 2e] VA SWRM HW_VERSION = %#08x (expect 0x02010000)\n", ver);
	if (ver == 0u || ver == 0xffffffffu) {
		wsay("[step 2e FAIL] VA SWRM not responding\n");
		return false;
	}

	/* Double software reset + bus ctrl (swrm_runtime_resume / swrm_master_init) */
	wmic_wr32(wmic_swrm_va, WSWRM_COMP_SW_RESET, 1u);
	wmic_wr32(wmic_swrm_va, WSWRM_COMP_SW_RESET, 1u);
	wmic_wr32(wmic_swrm_va, WSWRM_MCP_BUS_CTRL, 1u);

	/* 9.6 MHz initial bus: 50 rows (1<<3), 2 cols (0), SSP = 2*9.6M/(50*2*4000)-1 = 47 (0x2f) */
	wmic_wr32(wmic_swrm_va, WSWRM_MCP_FRAME_CTRL_BANK(0), (47u << 16) | (1u << 3) | 0u);
	wmic_wr32(wmic_swrm_va, WSWRM_ENUMERATOR_CFG, 1u);
	wmic_upd32(wmic_swrm_va, WSWRM_MCP_CFG, 0x003e0000u, 0x003e0000u);
	wmic_wr32(wmic_swrm_va, WSWRM_CMD_FIFO_CFG, 3u);
	wmic_wr32(wmic_swrm_va, WSWRM_LINK_MANAGER_EE, 1u);
	wmic_wr32(wmic_swrm_va, WSWRM_COMP_CFG, 2u);
	wmic_wr32(wmic_swrm_va, WSWRM_V2_IRQ_CLEAR, 0xffffffffu);
	wmic_wr32(wmic_swrm_va, WSWRM_V2_IRQ_CPU_EN, WSWRM_IRQ_MASK);
	wmic_wr32(wmic_swrm_va, WSWRM_COMP_CFG, 3u);
	wmic_wr32(wmic_swrm_va, WSWRM_V2_CLK_CTRL, 1u);
	wmic_swrm_up = true;

	bool linked = false;
	for (unsigned i = 0; i < 100u; i++) {
		if ((wmic_rd32(wmic_swrm_va, WSWRM_COMP_STATUS) & 1u) != 0u) {
			linked = true;
			break;
		}
		wmic_sleep_us(500u);
	}
	uint32_t st = wmic_rd32(wmic_swrm_va, WSWRM_COMP_STATUS);
	if (!linked) {
		wsay("[step 2e FAIL] VA SWRM link did not come up (COMP_STATUS=%#x)\n", st);
		return false;
	}
	wmic_upd32(wmic_swrm_va, WSWRM_CMD_FIFO_CFG, 0x80000000u, 0x80000000u);
	wsay("[step 2e OK] VA SWRM v2.1 link UP (COMP_STATUS=%#x MCP_STATUS=%#x)\n",
	    st, wmic_rd32(wmic_swrm_va, WSWRM_MCP_STATUS));
	return true;
}

static void
wmic_swrm_off(void)
{
	if (!wmic_swrm_up || wmic_swrm_va == 0) {
		return;
	}
	wmic_wr32(wmic_swrm_va, WSWRM_COMP_CFG, 0u);
	wmic_wr32(wmic_swrm_va, WSWRM_V2_IRQ_CPU_EN, 0u);
	wmic_wr32(wmic_swrm_va, WSWRM_V2_CLK_CTRL, 0u);
	wmic_wr32(wmic_swrm_va, WSWRM_COMP_SW_RESET, 1u);
	wmic_swrm_up = false;
	wmic_codec_dev = 0u;
}

static bool
wmic_enum_wcd9395(void)
{
	wmic_codec_dev = 0u;
	for (unsigned ms = 0; ms < 300u; ms++) {
		uint32_t slv = wmic_rd32(wmic_swrm_va, WSWRM_MCP_SLV_STATUS);
		for (uint8_t d = 1u; d <= 11u; d++) {
			uint64_t id = ((uint64_t)wmic_rd32(wmic_swrm_va, WSWRM_SLAVE_DEV_ID_2(d)) << 32) |
			    wmic_rd32(wmic_swrm_va, WSWRM_SLAVE_DEV_ID_1(d));
			uint32_t st = (slv >> (2u * d)) & 3u;
			if ((id & 0xffffffffffffULL) == WAFFLE_WCD9395_TX_ID && (st == 1u || st == 2u)) {
				wmic_codec_dev = d;
				wsay("[step 2f OK] WCD9395 TX slave enumerated: dev=%u id=%#014llx status=%u (%u ms)\n",
				    d, (unsigned long long)(id & 0xffffffffffffULL), st, ms);
				/* MIPI SDW 1.2 clk base=1 (19.2M), scale=2 (9.6M) */
				(void)wmic_swr_write_raw(d, WSWRS_SCP_CLK_BASE, 0x01u, wmic_next_cmd_id());
				(void)wmic_swr_write_raw(d, WSWRS_SCP_CLK_SCALE_BANK(0), 0x02u, wmic_next_cmd_id());
				(void)wmic_swr_write_raw(d, WSWRS_SCP_CLK_SCALE_BANK(1), 0x02u, wmic_next_cmd_id());
				return true;
			}
		}
		wmic_sleep_ms(1u);
	}
	wsay("[step 2f FAIL] WCD9395 TX slave (%#014llx) did not enumerate (MCP_SLV_STATUS=%#x)\n",
	    (unsigned long long)WAFFLE_WCD9395_TX_ID, wmic_rd32(wmic_swrm_va, WSWRM_MCP_SLV_STATUS));
	for (uint8_t d = 1u; d <= 11u; d++) {
		uint64_t id = ((uint64_t)wmic_rd32(wmic_swrm_va, WSWRM_SLAVE_DEV_ID_2(d)) << 32) |
		    wmic_rd32(wmic_swrm_va, WSWRM_SLAVE_DEV_ID_1(d));
		if (id != 0ULL) {
			wsay("  bus dev %u: id=%#014llx\n", d, (unsigned long long)(id & 0xffffffffffffULL));
		}
	}
	return false;
}

static bool
wmic_probe_chip_id(void)
{
	uint8_t id[4] = { 0 }, var = 0, scp0 = 0, scp1 = 0, ef = 0;
	bool ok = wmic_swr_read(wmic_codec_dev, WCD9395_DIG_CHIP_ID0, &id[0]) &&
	    wmic_swr_read(wmic_codec_dev, WCD9395_DIG_CHIP_ID1, &id[1]) &&
	    wmic_swr_read(wmic_codec_dev, WCD9395_DIG_CHIP_ID2, &id[2]) &&
	    wmic_swr_read(wmic_codec_dev, WCD9395_DIG_CHIP_ID3, &id[3]) &&
	    wmic_swr_read(wmic_codec_dev, WCD9395_VARIANT_ID, &var) &&
	    wmic_swr_read(wmic_codec_dev, WSWRS_SCP_DEV_ID_0, &scp0) &&
	    wmic_swr_read(wmic_codec_dev, WSWRS_SCP_DEV_ID_1, &scp1);
	(void)wmic_swr_read(wmic_codec_dev, WCD9395_EFUSE_REG, &ef);
	wsay("[step 2g %s] WCD9395 ID=%#02x.%#02x.%#02x.%#02x var=%#02x efuse=%#02x scp=%#02x.%#02x\n",
	    ok ? "OK" : "FAIL", id[0], id[1], id[2], id[3], var, ef, scp0, scp1);
	return ok;
}

/* ---- WCD9395 Init, Mic Routing, SWR v2.1 Datapath & TX Macro Decimator ------------------------- */

static const struct wmic_route_cfg *
wmic_cur_route(void)
{
	return &wmic_routes[wmic_sel < 4u ? wmic_sel : 0u];
}

static uint8_t
wmic_cur_dec(void)
{
	if (wmic_dec_override <= 7u) {
		return (uint8_t)wmic_dec_override;
	}
	return wmic_cur_route()->default_dec;
}

/* Exact register sequence from OnePlus 12 wcd939x_dlkm.ko :: wcd939x_init_reg() + set_micbias_data() */
static bool
wmic_wcd9395_init(void)
{
	/* Clear interrupt level regs + program 2700 mV MICBIAS1..4 (vout=0x22) */
	if (!wmic_codec_put(WCD9395_INTR_LEVEL_0, 0u, 0xffu) ||
	    !wmic_codec_put(WCD9395_INTR_LEVEL_0 + 1u, 0u, 0xffu) ||
	    !wmic_codec_put(WCD9395_INTR_LEVEL_0 + 2u, 0u, 0xffu) ||
	    !wmic_codec_bits(WCD9395_ANA_MICB1, 0x3fu, WCD9395_MICBIAS_VOUT_2700MV) ||
	    !wmic_codec_bits(WCD9395_ANA_MICB2, 0x3fu, WCD9395_MICBIAS_VOUT_2700MV) ||
	    !wmic_codec_bits(WCD9395_ANA_MICB3, 0x3fu, WCD9395_MICBIAS_VOUT_2700MV) ||
	    !wmic_codec_bits(WCD9395_ANA_MICB4, 0x3fu, WCD9395_MICBIAS_VOUT_2700MV)) {
		return false;
	}
	/* ANA_BIAS enable + 10 ms precharge */
	if (!wmic_codec_bits(WCD9395_ANA_BIAS, 0x80u, 0x80u) ||
	    !wmic_codec_bits(WCD9395_ANA_BIAS, 0x40u, 0x40u)) {
		return false;
	}
	wmic_sleep_ms(10u);
	if (!wmic_codec_bits(WCD9395_ANA_BIAS, 0x40u, 0x00u) ||
	    !wmic_codec_bits(WCD9395_HPH_RDAC_HD2_L, 0x3fu, 0x15u) ||
	    !wmic_codec_bits(WCD9395_HPH_RDAC_HD2_R, 0x3fu, 0x15u) ||
	    !wmic_codec_bits(WCD9395_CDC_DMIC_CTL, 0x02u, 0x02u) ||
	    !wmic_codec_bits(WCD9395_TXFE_STG2CASC_ULP, 0xffu, 0x14u) ||
	    !wmic_codec_bits(WCD9395_TXFE_STG2MAIN_ULP, 0x1fu, 0x08u) ||
	    !wmic_codec_bits(WCD9395_MICB1_TEST_CTL_1, 0xe0u, 0xe0u) ||
	    !wmic_codec_bits(WCD9395_MICB2_TEST_CTL_1, 0xe0u, 0xe0u) ||
	    !wmic_codec_bits(WCD9395_MICB3_TEST_CTL_1, 0xe0u, 0xe0u) ||
	    !wmic_codec_bits(WCD9395_MICB4_TEST_CTL_1, 0xe0u, 0xe0u) ||
	    !wmic_codec_bits(WCD9395_TX_3_4_TEST_BLK_EN2, 0x01u, 0x00u) ||
	    /* qcom,wcd-disable-legacy-surge = (true) in OnePlus 12 DT => clear bits 7 & 6 */
	    !wmic_codec_bits(WCD9395_HPH_SURGE_EN, 0xc0u, 0x00u) ||
	    !wmic_codec_bits(WCD9395_HPH_CLSH_CTL, 0x12u, 0x12u) ||
	    !wmic_codec_bits(WCD9395_ANA_RX_SUPPLIES, 0x80u, 0x80u)) {
		return false;
	}
	wmic_codec_up = true;
	wsay("[step 3a OK] WCD9395 init_reg + MICBIAS 2700 mV complete\n");
	return true;
}

static bool
wmic_swr_port_program(uint8_t bank, bool send_div2, uint16_t si)
{
	const struct wmic_route_cfg *rt = wmic_cur_route();
	uint8_t p = rt->slave_dp;
	uint8_t mp = rt->master_port;
	bool use_9600 = (wmic_clk_khz >= 9600u);
	/* qcom,swr-tx-port-params: DP1=(0,1) at both 9.6M/4.8M; DP2=(0,2) at 9.6M, (1,0) at 4.8M */
	uint8_t off1 = (p == 1u && !use_9600) ? 1u : rt->offset1;
	uint8_t lane = (p == 1u && !use_9600) ? 0u : rt->lane_ctrl;
	if (wmic_lane_override <= 7u) {
		lane = (uint8_t)wmic_lane_override;
	}

	if (send_div2) {
		(void)wmic_swr_write_raw(0x0fu, WSWRS_SCP_HOST_CLK_DIV2_BANK(bank), 0x01u, wmic_next_cmd_id());
	}
	/* Word length = 1 bit (0) on slave (0x0103) & master (0x102c), port ctrl = 0 on slave (0x0102). */
	(void)wmic_swr_write_raw(wmic_codec_dev, WSWRS_DP_BLOCK_CTRL1(p), 0x00u, wmic_next_cmd_id());
	(void)wmic_swr_write_raw(wmic_codec_dev, WSWRS_DP_PORT_CTRL(p), 0x00u, wmic_next_cmd_id());
	wmic_wr32(wmic_swrm_va, WSWRM_DP_BLOCK_CTRL1(mp), 0x00u);
	/* Slave DPn (bank) */
	(void)wmic_swr_write_raw(wmic_codec_dev, WSWRS_DP_CH_EN_BANK(p, bank), rt->slave_ch_mask, wmic_next_cmd_id());
	(void)wmic_swr_write_raw(wmic_codec_dev, WSWRS_DP_SI_1_BANK(p, bank), (uint8_t)(si & 0xffu), wmic_next_cmd_id());
	(void)wmic_swr_write_raw(wmic_codec_dev, WSWRS_DP_SI_2_BANK(p, bank), (uint8_t)((si >> 8) & 0xffu), wmic_next_cmd_id());
	(void)wmic_swr_write_raw(wmic_codec_dev, WSWRS_DP_OFF1_BANK(p, bank), off1, wmic_next_cmd_id());
	(void)wmic_swr_write_raw(wmic_codec_dev, WSWRS_DP_OFF2_BANK(p, bank), 0u, wmic_next_cmd_id());
	(void)wmic_swr_write_raw(wmic_codec_dev, WSWRS_DP_LANE_BANK(p, bank), lane, wmic_next_cmd_id());

	/* Master DP (swrm_copy_data_port_config in SM8650 swr_ctrl_dlkm.ko: 0x1024/0x1028/0x1034/0x103c) */
	uint32_t port_ctrl = ((uint32_t)rt->master_ch_mask << 24) |
	    ((uint32_t)off1 << 8) | (uint32_t)(si & 0xffu);
	wmic_wr32(wmic_swrm_va, WSWRM_DP_PORT_CTRL_BANK(mp, bank), port_ctrl);
	wmic_wr32(wmic_swrm_va, WSWRM_DP_LANE_CTRL_BANK(mp, bank), lane);
	wmic_wr32(wmic_swrm_va, WSWRM_DP_HCTRL_BANK(mp, bank), 0xf0u);
	wmic_wr32(wmic_swrm_va, WSWRM_DP_BLOCK_CTRL3_BANK(mp, bank), 0x00u);
	wmic_wr32(wmic_swrm_va, WSWRM_DP_SAMPLECTRL2_BANK(mp, bank), (uint32_t)((si >> 8) & 0xffu));
	return true;
}

static bool
wmic_datapath_on(void)
{
	const struct wmic_route_cfg *rt = wmic_cur_route();
	bool use_9600 = (wmic_clk_khz >= 9600u);
	/*
	 * SM8650 swr_ctrl_dlkm.ko (50 rows x 16 cols = 0x0f for both 4.8 MHz and 9.6 MHz):
	 *   4.8 MHz (1-mic ADC_LP default): clk_div=2 (1<<8), ssp=2 (2<<16), scale=3, WCD 0x3405=1, si=1
	 *   9.6 MHz (waffle_mic_clk=9600):  clk_div=1 (0<<8), ssp=5 (5<<16), scale=2, WCD 0x3405=0, si=3
	 */
	uint8_t  wcd_rate  = use_9600 ? 0u : 1u;
	uint8_t  sdw_scale = use_9600 ? 2u : 3u;
	uint32_t clk_div   = use_9600 ? 0u : 1u;
	uint32_t ssp_val   = use_9600 ? 5u : 2u;
	uint16_t si        = (wmic_si_override != 0u) ? (uint16_t)wmic_si_override : 1u;
	uint8_t  frame_byte = (1u << 3) | 7u; /* 50 rows x 16 cols = 0x0f */

	uint8_t scp_ctl = 0;
	if (!wmic_swr_read(wmic_codec_dev, WSWRS_SCP_CONTROL, &scp_ctl)) {
		return false;
	}
	uint8_t slv_next = (scp_ctl & 0x40u) ? 0u : 1u;
	if (!wmic_codec_bits(WCD9395_SWR_TX_CLK_RATE,
	    slv_next ? 0xf0u : 0x0fu, (uint8_t)(slv_next ? (wcd_rate << 4) : wcd_rate))) {
		return false;
	}

	uint8_t mstr_cur = (uint8_t)(wmic_rd32(wmic_swrm_va, WSWRM_MCP_STATUS) & 1u);
	uint8_t next = (uint8_t)(mstr_cur ^ 1u);

	wmic_wr32(wmic_swrm_va, WSWRM_V2_IRQ_CPU_EN, WSWRM_IRQ_MASK);
	/* Do not broadcast HOST_CLK_DIV2=1 (double-divides PDM clock and causes constant periodic tone). */
	(void)wmic_swr_port_program(next, false, si);

	uint32_t cur_fc = wmic_rd32(wmic_swrm_va, WSWRM_MCP_FRAME_CTRL_BANK(next));
	uint32_t new_fc = (cur_fc & ~0x00ff07ffu) | (ssp_val << 16) | (clk_div << 8) | frame_byte;
	wmic_wr32(wmic_swrm_va, WSWRM_MCP_FRAME_CTRL_BANK(next), new_fc);

	/* Update MIPI SDW 1.2 clk base/scale for next bank before switching */
	(void)wmic_swr_write_raw(wmic_codec_dev, WSWRS_SCP_CLK_BASE, 0x01u, wmic_next_cmd_id());
	(void)wmic_swr_write_raw(wmic_codec_dev, WSWRS_SCP_CLK_SCALE_BANK(next), sdw_scale, wmic_next_cmd_id());

	/* Broadcast bank switch (dev=0xf, cmd_id=0xf) */
	(void)wmic_swr_write_raw(0x0fu, WSWRS_SCP_FRAME_CTRL_BANK(next), frame_byte, 0x0fu);
	wmic_sleep_ms(10u);

	wmic_active_bank = (uint8_t)(wmic_rd32(wmic_swrm_va, WSWRM_MCP_STATUS) & 1u);
	if (wmic_active_bank != next) {
		wsay("[step 3b FAIL] SWR bank switch failed: wanted %u, MCP_STATUS bank=%u\n",
		    next, wmic_active_bank);
		return false;
	}

	/* Mirror config & clock scale into now-inactive bank */
	uint8_t other = (uint8_t)(next ^ 1u);
	(void)wmic_swr_write_raw(wmic_codec_dev, WSWRS_SCP_CLK_BASE, 0x01u, wmic_next_cmd_id());
	(void)wmic_swr_write_raw(wmic_codec_dev, WSWRS_SCP_CLK_SCALE_BANK(other), sdw_scale, wmic_next_cmd_id());
	(void)wmic_swr_port_program(other, false, si);
	(void)wmic_codec_bits(WCD9395_SWR_TX_CLK_RATE,
	    slv_next ? 0x0fu : 0xf0u, (uint8_t)(slv_next ? wcd_rate : (wcd_rate << 4)));

	uint8_t dp_en = 0, dp_si = 0, dp_ln = 0, dp_blk = 0;
	uint8_t lane = (rt->slave_dp == 1u && !use_9600) ? 0u : rt->lane_ctrl;
	if (wmic_lane_override <= 7u) {
		lane = (uint8_t)wmic_lane_override;
	}
	(void)wmic_swr_read(wmic_codec_dev, WSWRS_DP_CH_EN_BANK(rt->slave_dp, next), &dp_en);
	(void)wmic_swr_read(wmic_codec_dev, WSWRS_DP_SI_1_BANK(rt->slave_dp, next), &dp_si);
	(void)wmic_swr_read(wmic_codec_dev, WSWRS_DP_LANE_BANK(rt->slave_dp, next), &dp_ln);
	(void)wmic_swr_read(wmic_codec_dev, WSWRS_DP_BLOCK_CTRL1(rt->slave_dp), &dp_blk);
	uint32_t m_blk  = wmic_rd32(wmic_swrm_va, WSWRM_DP_BLOCK_CTRL1(rt->master_port));
	uint32_t m_lane = wmic_rd32(wmic_swrm_va, WSWRM_DP_LANE_CTRL_BANK(rt->master_port, next));
	uint32_t m_pctl = wmic_rd32(wmic_swrm_va, WSWRM_DP_PORT_CTRL_BANK(rt->master_port, next));
	wsay("[step 3b OK] SWR datapath UP: bank=%u clk=%ukHz DP%u->MP%u ch=%#x si=%u lane=%u (slv=%#x/%u/%u mstr_pctl=%#x mstr_ln=%u blk=%#x/%#x)\n",
	    wmic_active_bank, use_9600 ? 9600u : 4800u,
	    (unsigned)rt->slave_dp + 1u, (unsigned)rt->master_port,
	    (unsigned)rt->slave_ch_mask, (unsigned)si, (unsigned)lane,
	    dp_en, dp_si, dp_ln, m_pctl, m_lane, dp_blk, m_blk);
	return true;
}

static bool
wmic_adc_enable(void)
{
	const struct wmic_route_cfg *rt = wmic_cur_route();
	uint8_t gain = (wmic_gain > 20u) ? 20u : (uint8_t)wmic_gain;
	uint8_t wcd_rate = (wmic_clk_khz >= 9600u) ? 0u : 1u;
	uint8_t mode_val = rt->mode_val;
	if (wmic_adcmode_override > 0u && wmic_adcmode_override <= 7u) {
		mode_val = (rt->mode_mask == 0xf0u) ? (uint8_t)(wmic_adcmode_override << 4) : (uint8_t)wmic_adcmode_override;
	}

	if (wmic_adc_on == 0u) {
		wsay("[step 3c] WCD9395 MICBIAS & ADC left OFF (waffle_mic_adc=0 silence control)\n");
		return true;
	}
	/* wcd939x_micbias_control(MICB_ENABLE): clocks + test ctl2 + MICBIAS enable (0x40) */
	if (!wmic_codec_bits(WCD9395_CDC_DIG_CLK_CTL, 0xf0u, 0xf0u) ||
	    !wmic_codec_bits(WCD9395_CDC_ANA_CLK_CTL, 0x10u, 0x10u) ||
	    !wmic_codec_bits(WCD9395_CDC_ANA_TX_CLK_CTL, 0x01u, 0x01u) ||
	    !wmic_codec_bits(WCD9395_MICB1_TEST_CTL_2, 0x07u, 0x01u) ||
	    !wmic_codec_bits(WCD9395_MICB2_TEST_CTL_2, 0x07u, 0x01u) ||
	    !wmic_codec_bits(WCD9395_MICB3_TEST_CTL_2, 0x07u, 0x01u) ||
	    !wmic_codec_bits(WCD9395_MICB4_TEST_CTL_2, 0x07u, 0x01u) ||
	    !wmic_codec_bits(rt->micbias_reg, 0xc0u, 0x40u)) {
		return false;
	}
	wmic_sleep_ms(1u);
	/* ADC input MUX + analog gain + TX clock rate + wcd939x_enable_req() */
	if (!wmic_codec_bits(rt->mux_reg, rt->mux_mask, rt->mux_val) ||
	    !wmic_codec_bits(rt->gain_reg, 0x1fu, gain) ||
	    !wmic_codec_bits(WCD9395_CDC_ANA_CLK_CTL, 0x08u, 0x08u) ||
	    !wmic_codec_bits(WCD9395_CDC_ANA_CLK_CTL, 0x10u, 0x10u) ||
	    !wmic_codec_bits(WCD9395_SWR_TX_CLK_RATE, 0xffu, (uint8_t)(wcd_rate | (wcd_rate << 4))) ||
	    !wmic_codec_bits(WCD9395_CDC_REQ_CTL, 0x02u, 0x02u) ||
	    !wmic_codec_bits(WCD9395_CDC_REQ_CTL, 0x01u, 0x00u) ||
	    !wmic_codec_bits(rt->hpf_reg, rt->hpf_bit, rt->hpf_bit) ||
	    !wmic_codec_bits(rt->mode_reg, rt->mode_mask, mode_val) ||
	    !wmic_codec_bits(WCD9395_CDC_DIG_CLK_CTL, rt->dig_clk_bit, rt->dig_clk_bit) ||
	    !wmic_codec_bits(rt->hpf_reg, rt->hpf_bit, 0x00u)) {
		return false;
	}
	wsay("[step 3c OK] WCD9395 %s enabled (MICBIAS=%#04x gain=%udB mode=%#02x)\n",
	    rt->name, rt->micbias_reg, (unsigned)gain, mode_val);
	return true;
}

static void
wmic_adc_disable(void)
{
	if (!wmic_codec_up || wmic_codec_dev == 0u || !wmic_swrm_up) {
		return;
	}
	const struct wmic_route_cfg *rt = wmic_cur_route();
	(void)wmic_codec_bits(rt->mode_reg, rt->mode_mask, 0x00u);
	(void)wmic_codec_bits(WCD9395_CDC_DIG_CLK_CTL, rt->dig_clk_bit, 0x00u);
	(void)wmic_codec_bits(WCD9395_CDC_ANA_CLK_CTL, 0x18u, 0x00u);
	(void)wmic_codec_bits(rt->micbias_reg, 0xc0u, 0x00u);
	wmic_codec_up = false;
}

static void
wmic_tx_dec_apply_gain(uint8_t dec, bool unmute_now)
{
	if (wmic_tx_macro_va == 0) {
		return;
	}
	/* Digital gain (8-bit signed dB, 0x00=0 dB, 0x1c=+28 dB; HW supports up to +40 dB = 0x28) */
	int32_t dg = wmic_dgain_db;
	if (dg < -24) dg = -24;
	if (dg > 36)  dg = 36;
	wmic_wr32(wmic_tx_macro_va, WTX_VOL_CTL(dec), (uint32_t)(uint8_t)(int8_t)dg);
	if (unmute_now) {
		/* Re-assert decimator enable (bit 5) and PGA unmute (bit 4 clear) on pipeline reopen. */
		wmic_upd32(wmic_tx_macro_va, WTX_PATH_CTL(dec), 0x30u, 0x20u);
	}
}

static bool
wmic_tx_dec_on(void)
{
	const struct wmic_route_cfg *rt = wmic_cur_route();
	uint8_t dec = wmic_cur_dec();
	wmic_dec_idx = dec;

	/* lpass_cdc_tx_macro_put_dec_enum(): clear VA_MACRO+0x94 bit 7 to route SWR_MIC to TX macro */
	wmic_upd32(wmic_va_macro_va, WVA_SWR_MIC_SEL, 0x80u, 0x00u);

	/* Select analog SWR_MIC input (CFG0 bit 7 = 0 for analog ADC; 1 is DMIC/SWR_DMIC) and 48 kHz */
	wmic_upd32(wmic_tx_macro_va, WTX_PATH_CFG0(dec), 0x80u, 0x00u);
	wmic_upd32(wmic_tx_macro_va, WTX_ADC_MUX_CFG0(dec), 0x0fu, rt->smic_sel);
	wmic_upd32(wmic_tx_macro_va, WTX_ADC_MUX_CFG1(dec), 0x03u, 0x01u); /* SWR_MIC */
	wmic_upd32(wmic_tx_macro_va, WTX_PATH_CTL(dec), 0x0fu, 0x04u);     /* 48 kHz */

	/* PRE_PMU: normal decimator mode (0), PGA muted (bit 4) */
	wmic_upd32(wmic_tx_macro_va, WTX_PATH_CFG0(dec), 0x06u, 0x00u);
	wmic_upd32(wmic_tx_macro_va, WTX_PATH_CTL(dec), 0x10u, 0x10u);

	/* POST_PMU: enable decimator (bit 5), settle HPF at 150 Hz (cut-off 2) */
	wmic_upd32(wmic_tx_macro_va, WTX_PATH_CTL(dec), 0x20u, 0x20u);
	uint32_t cfg0 = wmic_rd32(wmic_tx_macro_va, WTX_PATH_CFG0(dec));
	wmic_saved_hpf = (uint8_t)((cfg0 >> 5) & 0x03u);
	if (wmic_saved_hpf != 2u) {
		wmic_upd32(wmic_tx_macro_va, WTX_PATH_CFG0(dec), 0x60u, 2u << 5);
		wmic_upd32(wmic_tx_macro_va, WTX_PATH_SEC2(dec), 0x03u, 0x02u);
		wmic_upd32(wmic_tx_macro_va, WTX_PATH_SEC2(dec), 0x03u, 0x01u);
		wmic_sleep_ms(6u);
	}
	wmic_tx_dec_apply_gain(dec, false);
	/* Analog ADC unmute settle delay (stock lpass_cdc_tx_macro_dlkm.ko uses 100 ms for analog SWR_MIC) */
	wmic_sleep_ms(100u);
	/* Unmute PGA */
	wmic_upd32(wmic_tx_macro_va, WTX_PATH_CTL(dec), 0x10u, 0x00u);
	if (wmic_saved_hpf != 2u) {
		wmic_sleep_ms(30u);
		wmic_upd32(wmic_tx_macro_va, WTX_PATH_CFG0(dec), 0x60u, (uint32_t)wmic_saved_hpf << 5);
		wmic_upd32(wmic_tx_macro_va, WTX_PATH_SEC2(dec), 0x03u, 0x02u);
		wmic_sleep_us(25u);
		wmic_upd32(wmic_tx_macro_va, WTX_PATH_SEC2(dec), 0x03u, 0x01u);
	}
	wmic_dec_up = true;
	wsay("[step 3d OK] TX Macro DEC%u UP (SMIC=%u mux=%#x/%#x ctl=%#x cfg0=%#x vol=%#x)\n",
	    (unsigned)dec, (unsigned)rt->smic_sel,
	    wmic_rd32(wmic_tx_macro_va, WTX_ADC_MUX_CFG0(dec)),
	    wmic_rd32(wmic_tx_macro_va, WTX_ADC_MUX_CFG1(dec)),
	    wmic_rd32(wmic_tx_macro_va, WTX_PATH_CTL(dec)),
	    wmic_rd32(wmic_tx_macro_va, WTX_PATH_CFG0(dec)),
	    wmic_rd32(wmic_tx_macro_va, WTX_VOL_CTL(dec)));
	return true;
}

static void
wmic_tx_dec_off(void)
{
	if (!wmic_dec_up || wmic_tx_macro_va == 0) {
		return;
	}
	uint8_t dec = wmic_dec_idx;
	wmic_upd32(wmic_tx_macro_va, WTX_PATH_CTL(dec), 0x10u, 0x10u);
	wmic_upd32(wmic_tx_macro_va, WTX_PATH_CTL(dec), 0x20u, 0x00u);
	wmic_upd32(wmic_tx_macro_va, WTX_PATH_CTL(dec), 0x40u, 0x40u);
	wmic_upd32(wmic_tx_macro_va, WTX_PATH_CTL(dec), 0x40u, 0x00u);
	wmic_upd32(wmic_tx_macro_va, WTX_ADC_MUX_CFG0(dec), 0x0fu, 0x00u);
	wmic_dec_up = false;
}

