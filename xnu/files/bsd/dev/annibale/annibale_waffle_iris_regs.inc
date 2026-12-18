/*
 * OnePlus 12 (waffle, SM8650 / "pineapple") Iris VPU v3.3 register map & tables.
 *
 * Verified against OnePlus 12 live-dts.txt, stock msm_video.ko (pineapple_data /
 * pineapple_reg_preset_table / iris33_ops), dmesg-coloros.txt, mainline Linux
 * gcc-sm8650.c, videocc-sm8550.c (qcom,sm8650-videocc), and iris_vpu3x.c.
 */

/* Bounded sliding-window copy chunk (4 MiB; matches annibale_carveout.h) */
#define WAFFLE_IRIS_CARVEOUT_CHUNK      0x00400000u

/* SM8650 GCC video offsets (0x00100000, gcc-sm8650.c) */
#define WAFFLE_GCC_VIDEO_BCR            0x32000u
#define WAFFLE_GCC_VIDEO_AHB_CBCR       0x32004u
#define WAFFLE_GCC_VIDEO_AXI0_CBCR      0x32018u /* BRANCH_HALT_SKIP; bit 2 = AXI0_CLK_ARES */
#define WAFFLE_GCC_VIDEO_AXI1_CBCR      0x32024u /* CVP AXI1 (diagnostic only) */
#define WAFFLE_GCC_VIDEO_XO_CBCR        0x32030u /* fixed enable in gcc_sm8650_probe */

/* SM8650 VIDEO_CC offsets (0x0aaf0000, videocc-sm8550.c qcom,sm8650-videocc) */
#define WAFFLE_VIDCC_PLL0_MODE          0x0000u
#define WAFFLE_VIDCC_PLL0_OPMODE        0x0004u
#define WAFFLE_VIDCC_PLL0_STATE         0x0008u
#define WAFFLE_VIDCC_PLL0_STATUS        0x000cu
#define WAFFLE_VIDCC_PLL0_L_VAL         0x0010u
#define WAFFLE_VIDCC_PLL0_ALPHA_VAL     0x0014u
#define WAFFLE_VIDCC_PLL0_USER_CTL      0x0018u
#define WAFFLE_VIDCC_PLL0_USER_CTL_U    0x001cu
#define WAFFLE_VIDCC_PLL0_CONFIG_CTL    0x0020u
#define WAFFLE_VIDCC_PLL0_CONFIG_CTL_U  0x0024u
#define WAFFLE_VIDCC_PLL0_CONFIG_CTL_U1 0x0028u
#define WAFFLE_VIDCC_PLL0_TEST_CTL      0x002cu
#define WAFFLE_VIDCC_PLL0_TEST_CTL_U    0x0030u
#define WAFFLE_VIDCC_PLL0_TEST_CTL_U1   0x0034u
#define WAFFLE_VIDCC_PLL0_TEST_CTL_U2   0x0038u

/* SM8650 Lucid Ole video_cc_pll0_config (588 MHz VCO; /3 RO div => 196 MHz) */
#define WAFFLE_PLL0_L_VAL_CFG           0x4444001eu /* ringosc=0x44, cal=0x44, l=0x1e */
#define WAFFLE_PLL0_ALPHA_CFG           0x0000a000u
#define WAFFLE_PLL0_USER_CTL_CFG        0x00000000u
#define WAFFLE_PLL0_USER_CTL_U_CFG      0x00000005u
#define WAFFLE_PLL0_CONFIG_CTL_CFG      0x20485699u
#define WAFFLE_PLL0_CONFIG_CTL_U_CFG    0x00182261u
#define WAFFLE_PLL0_CONFIG_CTL_U1_CFG   0x82aa299cu
#define WAFFLE_PLL0_TEST_CTL_CFG        0x00000000u
#define WAFFLE_PLL0_TEST_CTL_U_CFG      0x00000003u
#define WAFFLE_PLL0_TEST_CTL_U1_CFG     0x00009000u
#define WAFFLE_PLL0_TEST_CTL_U2_CFG     0x00000034u
#define WAFFLE_PLL_OUTCTRL              (1u << 0)
#define WAFFLE_PLL_RESET_N              (1u << 2)
#define WAFFLE_PLL_LOCK_DET             (1u << 31)
#define WAFFLE_PLL_VOTE_RUN             (1u << 25)
#define WAFFLE_PLL_OUT_MASK             0x7u

#define WAFFLE_VIDCC_MVS0_CMD_RCGR      0x8000u
#define WAFFLE_VIDCC_MVS0_CFG_RCGR      0x8004u
#define WAFFLE_VIDCC_MVS0C_BCR          0x8048u
#define WAFFLE_VIDCC_MVS0C_GDSCR        0x804cu /* status +4 (0x8050): bit16 ON, bit15 OFF */
#define WAFFLE_VIDCC_MVS0C_CBCR         0x8064u /* BRANCH_HALT; bit 2 = MVS0C_CLK_ARES */
#define WAFFLE_VIDCC_MVS0C_DIV2_CDIVR   0x8070u /* READ-ONLY divider */
#define WAFFLE_VIDCC_MVS0_BCR           0x80a0u
#define WAFFLE_VIDCC_MVS0_GDSCR         0x80a4u /* status +4 (0x80a8): bit16 ON, bit15 OFF */
#define WAFFLE_VIDCC_MVS0_CBCR          0x80b8u /* BRANCH_HALT_SKIP, HWCG bit 1 */
#define WAFFLE_VIDCC_MVS0_DIV_CDIVR     0x80c4u /* READ-ONLY divider */
#define WAFFLE_VIDCC_INTERFACE_BCR      0x80f0u
#define WAFFLE_VIDCC_AHB_CBCR           0x80f4u /* critical */
#define WAFFLE_VIDCC_XO_CMD_RCGR        0x810cu
#define WAFFLE_VIDCC_XO_CFG_RCGR        0x8110u
#define WAFFLE_VIDCC_XO_CBCR            0x8124u /* critical; bit 2 = XO_CLK_ARES */
#define WAFFLE_VIDCC_MVS0_SHIFT_CBCR    0x8128u
#define WAFFLE_VIDCC_MVS0C_SHIFT_CBCR   0x812cu
#define WAFFLE_VIDCC_SLEEP_CBCR         0x8150u /* SM8650 critical (SM8550 was 0x8140) */
#define WAFFLE_CBCR_ARES_BIT            (1u << 2)

/* SM8650 Iris VPU3.3 MMIO offsets (0x0aa00000, iris_vpu3x.c & msm_video.ko) */
#define WAFFLE_VPU_HW_VERSION           0xb0000u
#define WAFFLE_VPU_TZ_CTL_AXI_CLK_CFG   0xc0014u
#define WAFFLE_VPU_TZ_QNS4PDXFIFO_RST   0xc0018u
#define WAFFLE_VPU_AON_MVP_NOC_SW_RST   0xe0018u
#define WAFFLE_VPU_AON_MVP_NOC_CLK_CTL  0xe0020u
#define WAFFLE_VPU_AON_SPARE            0xe0028u
#define WAFFLE_VPU_DEV_REGION_SIZE      0x3000u /* QTimer + QDSS + AON (3 x 4 KiB) */

struct waffle_iris_reg_preset {
	uint32_t off;
	uint32_t val;
	uint32_t mask;
};

struct waffle_iris_platform_info {
	const char *soc_name;
	const char *vpu_rev;
	const char *fw_primary;
	const char *fw_fallback;
	uint64_t    video_mem_phys;
	uint32_t    video_mem_size;
	uint32_t    pas_id;
	uint32_t    dev_region_iova;
	uint32_t    dev_region_size;
	uint32_t    vpp_pipes;
	uint32_t    sid_non_pixel;
	uint32_t    sid_pixel;
};

static const struct waffle_iris_platform_info g_waffle_iris_platform = {
	.soc_name        = "SM8650",
	.vpu_rev         = "VPU3.3",
	.fw_primary      = "vpu33_4v.mbn",
	.fw_fallback     = "vpu33_p4.mbn",
	.video_mem_phys  = WAFFLE_IRIS_VIDEO_MEM_PHYS,
	.video_mem_size  = WAFFLE_IRIS_VIDEO_MEM_SIZE,
	.pas_id          = IRIS_PAS_ID,
	.dev_region_iova = IRIS_IOVA_DEV_QTIMER,
	.dev_region_size = WAFFLE_VPU_DEV_REGION_SIZE,
	.vpp_pipes       = 4u,
	.sid_non_pixel   = IRIS_SID_NON_PIXEL,
	.sid_pixel       = IRIS_SID_PIXEL,
};

/* Verified verbatim from stock OnePlus 12 msm_video.ko pineapple_reg_preset_table */
static const struct waffle_iris_reg_preset g_waffle_iris_presets[] = {
	{ IRIS35_CORE_CLOCK_CONFIG, 0x00000000u, 0x00000011u },
	{ 0x13030u,                 0x33332222u, 0xffffffffu },
	{ 0x13034u,                 0x44444444u, 0xffffffffu },
	{ 0x13038u,                 0x00001022u, 0xffffffffu },
	{ 0x13040u,                 0x00000000u, 0xffffffffu },
	{ 0x13048u,                 0x0000ffffu, 0xffffffffu },
	{ 0x13430u,                 0x33332222u, 0xffffffffu },
	{ 0x13434u,                 0x44444444u, 0xffffffffu },
	{ 0x13438u,                 0x00001022u, 0xffffffffu },
	{ 0x13440u,                 0x00000000u, 0xffffffffu },
	{ 0x13448u,                 0x0000ffffu, 0xffffffffu },
	{ 0xa013cu,                 0x00000099u, 0xffffffffu },
};
