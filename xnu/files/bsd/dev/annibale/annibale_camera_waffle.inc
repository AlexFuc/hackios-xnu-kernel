/*
 * OnePlus 12 (waffle, SM8650 / pineapple) camera pipeline:
 *   - Front IMX615 full SM8650 hardware frame capture (CSIPHY4 v2.2.0 -> CSID-lite0 ->
 *     VFE-lite0 RDI0/WM0 @ 0x1400 -> CAMNOC RT3 -> apps_smmu SID 0x0800/0x20 S1 bypass -> DRAM)
 *   - Rear triple-camera safe read-only power-on + chip ID probe (LYT-808, IMX581, OV64B40)
 *   - Optional /dev/annibale-camera bridge for iOS cameracaptured (gated by waffle_cam_dev=1)
 *
 * Included by annibale_waffle_camera.c. All hardware offsets are verified against OnePlus 12
 * live-dts.txt, dmesg-coloros.txt, camcc-pineapple.c, crm.c, cam_csiphy_2_2_0_hwreg.h,
 * cam_ife_csid_lite880.h, cam_vfe_lite88x.h, cpastop_v880_100.h, and cam_cci_hwreg.h.
 */

#ifndef ANNIBALE_CAMERA_WAFFLE_INC
#define ANNIBALE_CAMERA_WAFFLE_INC

#include <kern/locks.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <sys/annibale_camera.h>
#include <sys/annibale_input.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/uio.h>
#include <vm/vm_kern.h>
#include "annibale_apps_smmu_private.h"

extern uint64_t kvtophys(vm_offset_t va);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);
#ifdef KERNEL
extern boolean_t ml_set_interrupts_enabled(boolean_t enable);
#endif

/* ---- SM8650 (pineapple / waffle) physical bases ----------------------------------------------------- */

#define WCAM_CPAS_PHYS                  0x0ac13000UL
#define WCAM_CPAS_SIZE                  0x00001000UL
#define WCAM_CCI0_PHYS                  0x0ac15000UL
#define WCAM_CCI1_PHYS                  0x0ac16000UL
#define WCAM_CCI_SIZE                   0x00001000UL
#define WCAM_CAMNOC_PHYS                0x0ac19000UL
#define WCAM_CAMNOC_SIZE                0x0000b000UL
#define WCAM_CSID_LITE0_PHYS            0x0accb000UL    /* csid-lite880 (0xa00) + vfe-lite880 (0x2800) */
#define WCAM_CSID_LITE0_SIZE            0x00002800UL
#define WCAM_CSIPHY0_PHYS               0x0ace4000UL    /* CSIPHY0 v2.2.0 (rear tele OV64B40 3x, phy_sel=1) */
#define WCAM_CSIPHY1_PHYS               0x0ace6000UL    /* CSIPHY1 v2.2.0 (rear main LYT-808 1x, phy_sel=2) */
#define WCAM_CSIPHY2_PHYS               0x0ace8000UL    /* CSIPHY2 v2.2.0 (rear uw IMX581 0.5x, phy_sel=3) */
#define WCAM_CSIPHY4_PHYS               0x0acec000UL    /* CSIPHY4 v2.2.0 (front IMX615, phy_sel=5) */
#define WCAM_CSIPHY_SIZE                0x00002000UL

/* Multi-cam readiness capability bits (K90-backward-compatible: K90 never sets bits 8..9). */
#ifndef ANNIBALE_CAM_INFO_FLAG_UW_READY
#define ANNIBALE_CAM_INFO_FLAG_UW_READY         (1u << 8)
#endif
#ifndef ANNIBALE_CAM_INFO_FLAG_TELE_READY
#define ANNIBALE_CAM_INFO_FLAG_TELE_READY       (1u << 9)
#endif
#define WCAM_CRM_PHYS                   0x0add7000UL    /* CAM_CRM v1 (0x5000: base + crm_v + crm_b + crm_c) */
#define WCAM_CRM_SIZE                   0x00005000UL
#define WCAM_APPS_SMMU_PHYS             0x15000000UL
#define WCAM_APPS_SMMU_SIZE             0x00100000UL

/* ---- SM8650 GCC camera clocks (base 0x00100000) ----------------------------------------------------- */

#define WCAM_GCC_QMIP_NRT_AHB_CBCR      0x26008u
#define WCAM_GCC_QMIP_RT_AHB_CBCR       0x2600cu
#define WCAM_GCC_HF_AXI_CBCR            0x26010u
#define WCAM_GCC_SF_AXI_CBCR            0x2601cu

/* ---- SM8650 CAMCC clocks & PLL0 (base 0x0ade0000, camcc-pineapple.c) -------------------------------- */

#define WCAM_PLL0_MODE                  0x0000u
#define WCAM_PLL0_OPMODE                0x0004u
#define WCAM_PLL0_STATE                 0x0008u
#define WCAM_PLL0_STATUS                0x000cu
#define WCAM_PLL0_L_VAL                 0x0010u
#define WCAM_PLL0_ALPHA_VAL             0x0014u
#define WCAM_PLL0_USER_CTL              0x0018u
#define WCAM_PLL0_USER_CTL_U            0x001cu
#define WCAM_PLL0_CONFIG_CTL            0x0020u
#define WCAM_PLL0_CONFIG_CTL_U          0x0024u
#define WCAM_PLL0_CONFIG_CTL_U1         0x0028u
#define WCAM_PLL0_TEST_CTL              0x002cu
#define WCAM_PLL0_TEST_CTL_U            0x0030u
#define WCAM_PLL0_TEST_CTL_U1           0x0034u
#define WCAM_PLL0_TEST_CTL_U2           0x0038u
#define WCAM_PLL_LOCK                   (1u << 31)
#define WCAM_PLL_VOTE_RUN               (1u << 25)

#define WCAM_CC_FAST_AHB_CMD            0x10018u
#define WCAM_CC_SLOW_AHB_CMD            0x10034u
#define WCAM_CC_CPHY_RX_CMD             0x1104cu
#define WCAM_CC_IFE_LITE_CMD            0x13000u
#define WCAM_CC_IFE_LITE_CBCR           0x13018u
#define WCAM_CC_CPAS_IFE_LITE_CBCR      0x13024u
#define WCAM_CC_IFE_LITE_CSID_CMD       0x13028u
#define WCAM_CC_IFE_LITE_CSID_CBCR      0x13040u
#define WCAM_CC_IFE_LITE_CPHY_RX_CBCR   0x1304cu
#define WCAM_CC_IFE_LITE_AHB_CBCR       0x13050u
#define WCAM_CC_ICP_CMD                 0x131a4u
#define WCAM_CC_ICP_CBCR                0x131bcu
#define WCAM_CC_ICP_AHB_CBCR            0x131c8u
#define WCAM_CC_CCI0_CMD                0x131ccu
#define WCAM_CC_CCI0_CBCR               0x131e4u
#define WCAM_CC_CCI1_CMD                0x131e8u
#define WCAM_CC_CCI1_CBCR               0x13200u
#define WCAM_CC_CPAS_AHB_CBCR           0x13220u
#define WCAM_CC_CPAS_FAST_AHB_CBCR      0x1322cu
#define WCAM_CC_CAMNOC_AXI_RT_CMD       0x1325cu
#define WCAM_CC_CAMNOC_AXI_RT_CBCR      0x13274u
#define WCAM_CC_CAMNOC_AXI_NRT_CBCR     0x13284u
#define WCAM_CC_CAMNOC_DCD_XO_CBCR      0x13290u
#define WCAM_CC_CAMNOC_XO_CBCR          0x13294u
#define WCAM_CC_QDSS_DEBUG_XO_CBCR      0x132b8u
#define WCAM_CC_TITAN_TOP_CFG_GDSCR     0x132c0u
#define WCAM_CC_CORE_AHB_CBCR           0x132d0u
#define WCAM_CC_XO_CMD                  0x132d4u
#define WCAM_CC_GDSC_CBCR               0x132ecu
#define WCAM_CC_SLEEP_CMD               0x132f0u
#define WCAM_CC_SLEEP_CBCR              0x13308u
#define WCAM_CC_DRV_XO_CBCR             0x13314u
#define WCAM_CC_DRV_AHB_CBCR            0x13318u
#define WCAM_CC_MCLK1_CMD               0x1501cu
#define WCAM_CC_MCLK1_CBCR              0x15034u
#define WCAM_CC_MCLK2_CMD               0x15038u
#define WCAM_CC_MCLK2_CBCR              0x15050u
#define WCAM_CC_MCLK3_CMD               0x15054u
#define WCAM_CC_MCLK3_CBCR              0x1506cu
#define WCAM_CC_CSI0PHYTIMER_CMD        0x150e0u /* camcc-pineapple.c: cam_cc_csi0phytimer_clk_src */
#define WCAM_CC_CSI0PHYTIMER_CBCR       0x150f8u /* camcc-pineapple.c: cam_cc_csi0phytimer_clk */
#define WCAM_CC_CSIPHY0_CBCR            0x150fcu /* camcc-pineapple.c: cam_cc_csiphy0_clk */
#define WCAM_CC_CSI1PHYTIMER_CMD        0x15104u
#define WCAM_CC_CSI1PHYTIMER_CBCR       0x1511cu
#define WCAM_CC_CSIPHY1_CBCR            0x15120u
#define WCAM_CC_CSI2PHYTIMER_CMD        0x15124u
#define WCAM_CC_CSI2PHYTIMER_CBCR       0x1513cu
#define WCAM_CC_CSIPHY2_CBCR            0x15140u
#define WCAM_CC_CSI4PHYTIMER_CMD        0x15164u
#define WCAM_CC_CSI4PHYTIMER_CBCR       0x1517cu
#define WCAM_CC_CSIPHY4_CBCR            0x15180u
#define WCAM_RCG_FIELDS                 (0x1fu | (7u << 8) | (3u << 12) | (1u << 20))

/* ---- SM8650 CAM_CRM v1 (base 0x0add7000, crm.c + clk-rcg2.c) ---------------------------------------- */

#define WCAM_CRM_CFG_PARAM_1            0x0004u
#define WCAM_CRM_ENABLE                 0x000cu
#define WCAM_CRM_RX_VCD                 7u
#define WCAM_CRM_RX_ACTIVE              (0x1060u + 0x000u + WCAM_CRM_RX_VCD * 4u)  /* 0x107c */
#define WCAM_CRM_RX_SLEEP               (0x1060u + 0x040u + WCAM_CRM_RX_VCD * 4u)  /* 0x10bc */
#define WCAM_CRM_RX_WAKE                (0x1060u + 0x080u + WCAM_CRM_RX_VCD * 4u)  /* 0x10fc */
#define WCAM_CRM_RX_IRQ_STATUS          (0x1060u + 0x100u + WCAM_CRM_RX_VCD * 4u)  /* 0x117c */
#define WCAM_CRM_RX_IRQ_CLEAR           (0x1060u + 0x140u + WCAM_CRM_RX_VCD * 4u)  /* 0x11bc */
#define WCAM_CRM_RX_IRQ_ENABLE          (0x1060u + 0x180u + WCAM_CRM_RX_VCD * 4u)  /* 0x11fc */
#define WCAM_CRM_RT_ACTIVE              (0x1060u + 0x3a0u)                          /* 0x1400 */
#define WCAM_CRM_RT_SLEEP               (0x1060u + 0x3e0u)                          /* 0x1440 */
#define WCAM_CRM_RT_WAKE                (0x1060u + 0x420u)                          /* 0x1480 */
#define WCAM_CRM_RT_IRQ_STATUS          (0x1060u + 0x4a0u)                          /* 0x1500 */
#define WCAM_CRM_RT_IRQ_CLEAR           (0x1060u + 0x4e0u)                          /* 0x1540 */
#define WCAM_CRM_RT_IRQ_ENABLE          (0x1060u + 0x520u)                          /* 0x1580 */
#define WCAM_CRM_C_BASE                 0x3000u
#define WCAM_CRM_C_VCD_STRIDE           0x0200u
#define WCAM_CRM_C_CFG_RCGR(vcd, lvl)   (WCAM_CRM_C_BASE + 0x110u + (vcd) * WCAM_CRM_C_VCD_STRIDE + 4u * (lvl))
#define WCAM_CRM_C_PLL_L_LUT(vcd, lvl)  (WCAM_CRM_C_BASE + 0x138u + (vcd) * WCAM_CRM_C_VCD_STRIDE + 4u * (lvl))

/* ---- SM8650 CPAS + CAMNOC (cpastop_v880_100.h) ------------------------------------------------------ */

#define WCAM_CPAS_HW_VERSION            0x0000u
#define WCAM_CPAS_HW_CAPABILITY         0x0004u
#define WCAM_CPAS_QCH_CTRL              0x005cu
#define WCAM_CPAS_QCH_STATUS            0x0060u
#define WCAM_CPAS_AON_CAM_SEL0          0x01e0u
#define WCAM_CPAS_AON_CAM_MASK          ((1u << 0) | (1u << 8)) /* cam_sel | mclk_sel */

#define WCAM_NOC_RT3_PRIO_LOW           0x9630u
#define WCAM_NOC_RT3_PRIO_HIGH          0x9634u
#define WCAM_NOC_RT3_URGENCY            0x9638u
#define WCAM_NOC_RT3_DANGER_LUT         0x9640u
#define WCAM_NOC_RT3_SAFE_LUT           0x9648u

/* ---- SM8650 CSID-lite880 + VFE-lite880 (base 0x0accb000) -------------------------------------------- */

#define WCAM_CSID_HW_VERSION            0x0000u
#define WCAM_CSID_RESET_CFG             0x000cu
#define WCAM_CSID_RESET_CMD             0x0010u
#define WCAM_CSID_IRQ_CMD               0x0014u
#define WCAM_CSID_RUP_AUP               0x0018u
#define WCAM_CSID_TOP_STATUS            0x007cu
#define WCAM_CSID_TOP_MASK              0x0080u
#define WCAM_CSID_TOP_CLEAR             0x0084u
#define WCAM_CSID_BUF_STATUS            0x008cu
#define WCAM_CSID_BUF_MASK              0x0090u
#define WCAM_CSID_BUF_CLEAR             0x0094u
#define WCAM_CSID_RX_STATUS             0x009cu
#define WCAM_CSID_RX_MASK               0x00a0u
#define WCAM_CSID_RX_CLEAR              0x00a4u
#define WCAM_CSID_PATH_STATUS           0x00ecu
#define WCAM_CSID_PATH_MASK             0x00f0u
#define WCAM_CSID_PATH_CLEAR            0x00f4u
#define WCAM_CSID_RDI1_PATH_STATUS      0x00fcu
#define WCAM_CSID_RDI1_PATH_MASK        0x0100u
#define WCAM_CSID_RDI1_PATH_CLEAR       0x0104u
#define WCAM_CSID_RX_CFG0               0x0200u
#define WCAM_CSID_RX_CFG1               0x0204u
#define WCAM_CSID_PATH_CFG0             0x0500u
#define WCAM_CSID_PATH_CTRL             0x0504u
#define WCAM_CSID_PATH_MULTI_VCDT       0x050cu
#define WCAM_CSID_PATH_CFG1             0x0510u
#define WCAM_CSID_PATH_ERR_REC0         0x0514u
#define WCAM_CSID_PATH_IRQ_SUB_PAT      0x0548u
#define WCAM_CSID_PATH_IRQ_SUB_PER      0x054cu
#define WCAM_CSID_PATH_PIX_DROP_PAT     0x0558u
#define WCAM_CSID_PATH_PIX_DROP_PER     0x055cu
#define WCAM_CSID_PATH_LINE_DROP_PAT    0x0560u
#define WCAM_CSID_PATH_LINE_DROP_PER    0x0564u
#define WCAM_CSID_PATH_HALT_STATUS      0x0568u
#define WCAM_CSID_RDI1_PATH_CFG0        0x0600u
#define WCAM_CSID_RDI1_PATH_CTRL        0x0604u
#define WCAM_CSID_RDI1_PATH_MULTI_VCDT  0x060cu
#define WCAM_CSID_RDI1_PATH_CFG1        0x0610u
#define WCAM_CSID_RDI1_PATH_ERR_REC0    0x0614u
#define WCAM_CSID_RDI1_PATH_IRQ_SUB_PAT 0x0648u
#define WCAM_CSID_RDI1_PATH_IRQ_SUB_PER 0x064cu
#define WCAM_CSID_RDI1_PATH_PIX_DROP_PAT 0x0658u
#define WCAM_CSID_RDI1_PATH_PIX_DROP_PER 0x065cu
#define WCAM_CSID_RDI1_PATH_LINE_DROP_PAT 0x0660u
#define WCAM_CSID_RDI1_PATH_LINE_DROP_PER 0x0664u
#define WCAM_CSID_RDI1_FMT_MEASURE_CFG0 0x0680u
#define WCAM_CSID_RDI1_FMT_MEASURE_CFG1 0x0684u
#define WCAM_CSID_RDI1_FMT_MEASURE0     0x0688u

#define WCAM_VFE_HW_VERSION             0x1000u
#define WCAM_VFE_BUS_HW_VERSION         0x1200u
#define WCAM_VFE_BUS_IRQ_MASK           0x1218u
#define WCAM_VFE_BUS_IRQ_CLEAR          0x1220u
#define WCAM_VFE_BUS_IRQ_STATUS         0x1228u
#define WCAM_VFE_BUS_IRQ_CMD            0x1230u
#define WCAM_VFE_BUS_OVF_CLEAR          0x1260u
#define WCAM_VFE_BUS_VIOLATION          0x1264u
#define WCAM_VFE_BUS_OVERFLOW           0x1268u
#define WCAM_VFE_BUS_OOB                0x1270u

/* VFE-lite880 BUS Client 0 (RDI0 / WM0) starts at 0x1400 (NOT 0x1700 like SM8750 vfe-lite980!). */
#define WCAM_WM0_CFG                    0x1400u
#define WCAM_WM0_ADDR                   0x1404u
#define WCAM_WM0_FRAME_INCR             0x1408u
#define WCAM_WM0_IMAGE_CFG0             0x140cu
#define WCAM_WM0_IMAGE_CFG1             0x1410u
#define WCAM_WM0_IMAGE_CFG2             0x1414u
#define WCAM_WM0_PACKER                 0x1418u
#define WCAM_WM0_HEADER                 0x1428u
#define WCAM_WM0_LINE_DONE              0x142cu
#define WCAM_WM0_IRQ_PERIOD             0x1430u
#define WCAM_WM0_IRQ_PATTERN            0x1434u
#define WCAM_WM0_PREFETCH               0x1460u
#define WCAM_WM0_PREFETCH_MAX           0x1464u
/* WCAM_WM0_SYS_CACHE (0x1468) MUST retain its reset value; writing 0 causes CAMNOC decode errors. */
#define WCAM_WM0_ADDR_CFG               0x1470u
#define WCAM_WM0_CONSUMED               0x1478u     /* addr_status_0 */
#define WCAM_WM0_LAST_ADDR              0x147cu     /* addr_status_1 */
#define WCAM_WM0_FIFO                   0x1480u     /* addr_status_2 */
#define WCAM_WM0_DBG_CFG                0x1488u
#define WCAM_WM0_DBG0                   0x148cu
#define WCAM_WM0_DBG1                   0x1490u

/* VFE-lite880 BUS Client 1 (RDI1 / WM1 for LYT-808 QPD/PDAF VC=0 DT=0x30) starts at 0x1500. */
#define WCAM_WM1_CFG                    0x1500u
#define WCAM_WM1_ADDR                   0x1504u
#define WCAM_WM1_FRAME_INCR             0x1508u
#define WCAM_WM1_IMAGE_CFG0             0x150cu
#define WCAM_WM1_IMAGE_CFG1             0x1510u
#define WCAM_WM1_IMAGE_CFG2             0x1514u
#define WCAM_WM1_PACKER                 0x1518u
#define WCAM_WM1_HEADER                 0x1528u
#define WCAM_WM1_LINE_DONE              0x152cu
#define WCAM_WM1_IRQ_PERIOD             0x1530u
#define WCAM_WM1_IRQ_PATTERN            0x1534u
#define WCAM_WM1_PREFETCH               0x1560u
#define WCAM_WM1_PREFETCH_MAX           0x1564u
/* WCAM_WM1_SYS_CACHE (0x1568) MUST retain its reset value. */
#define WCAM_WM1_ADDR_CFG               0x1570u
#define WCAM_WM1_CONSUMED               0x1578u
#define WCAM_WM1_LAST_ADDR              0x157cu
#define WCAM_WM1_FIFO                   0x1580u
#define WCAM_WM1_DBG_CFG                0x1588u
#define WCAM_WM1_DBG0                   0x158cu
#define WCAM_WM1_DBG1                   0x1590u
#define WCAM_WM_CFG_FRAME_BASED         (1u << 16)

#define WCAM_RDI0_DONE                  (1u << 1)
#define WCAM_RDI1_DONE                  (1u << 2)
#define WCAM_RUP_AUP_RDI0               0x00100010u
#define WCAM_RUP_AUP_RDI1               0x00200020u
#define WCAM_RX_FATAL                   0x019fa800u
#define WCAM_PATH_FATAL                 0x20186001u
#define WCAM_PD_SLOT_SIZE               0x00400000UL    /* 4 MiB per PD slot (LYT-808 4096x768 RAW10 = 3.75 MiB) */

/* ---- SM8650 apps_smmu (base 0x15000000, msm_cam_smmu_ife: iommus = <&apps_smmu 0x800 0x20>) --------- */

#define WCAM_SMMU_CR0                   0x0000u
#define WCAM_SMMU_IDR0                  0x0020u
#define WCAM_SMMU_IDR1                  0x0024u
#define WCAM_SMMU_IDR2                  0x0028u
#define WCAM_SMMU_TLBGSYNC              0x0070u
#define WCAM_SMMU_TLBGSTATUS            0x0074u
#define WCAM_SMMU_SMR(n)                (0x0800u + 4u * (n))
#define WCAM_SMMU_S2CR(n)               (0x0c00u + 4u * (n))
#define WCAM_SMMU_GR1_CBAR(n)           (0x0000u + 4u * (n))
#define WCAM_SMMU_GR1_CBA2R(n)          (0x0800u + 4u * (n))
#define WCAM_SMMU_SMR_VALID             (1u << 31)
#define WCAM_SMMU_SID_IFE               0x0800u
#define WCAM_SMMU_MASK_IFE              0x0020u
#define WCAM_SMMU_SMR_IFE_VAL           (WCAM_SMMU_SMR_VALID | (WCAM_SMMU_MASK_IFE << 16) | WCAM_SMMU_SID_IFE)
#define WCAM_SMMU_S2CR_TYPE             (3u << 16)
#define WCAM_SMMU_FAULT                 (2u << 16)
#define WCAM_SMMU_NSH                   (3u << 8)
#define WCAM_SMMU_CBAR_S1               0x1f300u
#define WCAM_SMMU_SCTLR                 0x0000u
#define WCAM_SMMU_ACTLR                 0x0004u
#define WCAM_SMMU_TCR2                  0x0010u
#define WCAM_SMMU_TTBR0                 0x0020u
#define WCAM_SMMU_TTBR1                 0x0028u
#define WCAM_SMMU_TCR                   0x0030u
#define WCAM_SMMU_MAIR0                 0x0038u
#define WCAM_SMMU_MAIR1                 0x003cu
#define WCAM_SMMU_FSR                   0x0058u
#define WCAM_SMMU_FSR_FAULT             0xc00001feu
#define WCAM_SMMU_FAR                   0x0060u
#define WCAM_SMMU_TLBIASID              0x0610u
#define WCAM_SMMU_TLBSYNC               0x07f0u
#define WCAM_SMMU_TLBSTATUS             0x07f4u
#define WCAM_SMMU_NO_WALKS              ((1u << 23) | (1u << 7))
#define WCAM_SMMU_S1_BYPASS_SCTLR       ((2u << 26) | (2u << 24) | (1u << 22) | (1u << 20) | \
                                         (15u << 16) | (1u << 6) | (1u << 5) | (1u << 2) | (1u << 1))
#define WCAM_SMMU_S1_BYPASS_TCR2        ((1u << 4) | (1u << 5) | (1u << 6))

/* ---- IMX615 exposure & frame buffer geometry -------------------------------------------------------- */

#define WCAM_SLOT_SIZE                  0x01000000UL    /* 16 MiB per slot (LYT-808 4096x3072 RAW10 = 15.00 MiB) */
#define WCAM_IMX615_BAYER_RGGB          0u              /* ColorOS reports RGGB; mode 1 has an even crop origin */
#define WCAM_IMX615_BLACK_10BIT         64u
#define WCAM_IMX615_MARGIN              18u             /* IMX615 CIT <= FLL - 18 */
#define WCAM_IMX615_FLL_MIN             2512u           /* mode 1 30 fps default */
#define WCAM_IMX615_FLL_MAX             10048u          /* ~7.5 fps floor */
#define WCAM_LYT808_FLL_FACTOR         2u
#define WCAM_IMX615_LINE_NS             13151u          /* 3768 / 286.52 MHz */
#define WCAM_IMX615_GAIN_UNITY          256u            /* linear 1x = 256 (Q8) */
#define WCAM_IMX615_GAIN_MAX            16384u          /* 64x (IMX615 analog reg max 1008 = 64x) */
#define WCAM_IMX615_SETTLE_DEFAULT      28u             /* mode 1 settle_count from qtech_imx615.bin */

/* ---- SM8650 CCI register offsets (cam_cci_hwreg.h) -------------------------------------------------- */

#define WCAM_CCI_HW_VERSION             0x0000u
#define WCAM_CCI_RESET_CMD              0x0004u
#define WCAM_CCI_RESET_ALL              0x0f73f3f7u
#define WCAM_CCI_QUEUE_START            0x0008u
#define WCAM_CCI_M_SCL_CTL(m)           ((m) == 0u ? 0x0100u : 0x0200u)
#define WCAM_CCI_M_SDA_CTL0(m)          ((m) == 0u ? 0x0104u : 0x0204u)
#define WCAM_CCI_M_SDA_CTL1(m)          ((m) == 0u ? 0x0108u : 0x0208u)
#define WCAM_CCI_M_SDA_CTL2(m)          ((m) == 0u ? 0x010cu : 0x020cu)
#define WCAM_CCI_M_MISC_CTL(m)          ((m) == 0u ? 0x0110u : 0x0210u)
#define WCAM_CCI_M_READ_DATA(m)         ((m) == 0u ? 0x0118u : 0x0218u)
#define WCAM_CCI_M_READ_LEVEL(m)        ((m) == 0u ? 0x011cu : 0x021cu)
#define WCAM_CCI_M_Q0_EXEC_CNT(m)       ((m) == 0u ? 0x0300u : 0x0500u)
#define WCAM_CCI_M_Q0_CTRL(m)           ((m) == 0u ? 0x0308u : 0x0508u)
#define WCAM_CCI_M_Q0_LOAD_DATA(m)      ((m) == 0u ? 0x0310u : 0x0510u)
#define WCAM_CCI_IRQ_GLOBAL_CLEAR       0x0c00u
#define WCAM_CCI_IRQ_MASK0              0x0c04u
#define WCAM_CCI_IRQ_CLEAR0             0x0c08u
#define WCAM_CCI_IRQ_STATUS0            0x0c0cu
#define WCAM_CCI_IRQ_RST_DONE           (1u << 24)
#define WCAM_CCI_M_RD_DONE(m)           ((m) == 0u ? (1u << 0) : (1u << 12))
#define WCAM_CCI_M_Q0_REPORT(m)         ((m) == 0u ? (1u << 4) : (1u << 16))
#define WCAM_CCI_M_ERROR(m)             ((m) == 0u ? 0x18000ee6u : 0x60ee6000u)
#define WCAM_CCI_M_Q0_START(m)          ((m) == 0u ? (1u << 0) : (1u << 2))

/* ---- Forward declarations of cross-file hooks for annibale_camera.c --------------------------------- */

bool annibale_waffle_camera_smmu_bank_retained(uint32_t bank);
bool annibale_waffle_camera_return_quiesce(void);

/* ---- Pipeline state --------------------------------------------------------------------------------- */

static vm_offset_t wcam_cpas, wcam_camnoc, wcam_csid, wcam_phy0, wcam_phy1, wcam_phy2, wcam_phy4, wcam_crm, wcam_smmu;
static vm_offset_t wcam_cci0, wcam_cci1;
static vm_offset_t wcam_buf_vbase;
static uint64_t wcam_buf_pbase[2];
static uint32_t wcam_buf_slots;
static uint32_t wcam_dma_bytes;
static uint32_t wcam_stride;

/* Dedicated contiguous PD DMA ring (up to 2 x 4 MiB = 8 MiB, allocated lazily for LYT-808 QPD) */
static vm_offset_t wcam_pd_vbase;
static uint64_t wcam_pd_pbase[2];
static uint32_t wcam_pd_slots;
static uint32_t wcam_pd_width, wcam_pd_height, wcam_pd_stride, wcam_pd_bytes, wcam_pd_dma_bytes;
static uint32_t wcam_pd_frame_flags, wcam_pd_ready_flags;
static bool wcam_pd_configured;
static uint32_t wcam_pd_diag_count;
static uint32_t wcam_boot_pdaf = 1u;
static bool wcam_boot_pdaf_parsed;

static uint32_t wcam_boot_frames = 3u;
static uint32_t wcam_boot_rt_mhz = 300u;
static uint32_t wcam_boot_settle = WCAM_IMX615_SETTLE_DEFAULT;
static uint32_t wcam_boot_bcm = 0u;
static uint32_t wcam_boot_rear = 0u;
static uint32_t wcam_boot_dev = 0u;
static uint32_t wcam_boot_keep_stream = 1u;

/* SMMU state */
static uint8_t wcam_smmu_slot = 0xffu;
static uint8_t wcam_smmu_bank = 0xffu;
static uint32_t wcam_smmu_page_size;
static uint32_t wcam_smmu_cb_offset;
static uint32_t wcam_smmu_stream_count;
static uint32_t wcam_smmu_cbar, wcam_smmu_cba2r;
static bool wcam_smmu_ready, wcam_smmu_sync_failed;

/* Clock / PHY / CSID runtime state */
static bool wcam_clocks_owned, wcam_pll_changed, wcam_crm_active, wcam_crm_failed;
static bool wcam_rcg_restore_failed;
static bool wcam_phy_on, wcam_phy_supplies_on, wcam_aon_switched;
static bool wcam_csid_clks_on, wcam_path_configured, wcam_submitted, wcam_reset_failed;
static bool wcam_sensor_powered, wcam_sensor_streaming;
static uint32_t wcam_aon_saved;
static uint32_t wcam_crm_rx_saved[3], wcam_crm_rt_saved[3];
static uint32_t wcam_crm_rx_irq_saved, wcam_crm_rt_irq_saved;
static uint32_t wcam_crm_changes;
static uint32_t wcam_cached_cpas_ver, wcam_cached_csid_ver, wcam_cached_vfe_ver;
static uint32_t wcam_overflow_stale;
static uint16_t wcam_wide_chip_id;
static uint16_t wcam_uw_chip_id;
static uint16_t wcam_tele_chip_id;
static bool wcam_boot_busy;
static bool wcam_dev_abort;

/* Saved PLL0 (LUCID_OLE: 14 regs) */
static const uint32_t wcam_pll0_offsets[] = {
	WCAM_PLL0_MODE, WCAM_PLL0_OPMODE, WCAM_PLL0_L_VAL, WCAM_PLL0_ALPHA_VAL,
	WCAM_PLL0_USER_CTL, WCAM_PLL0_USER_CTL_U, WCAM_PLL0_CONFIG_CTL, WCAM_PLL0_CONFIG_CTL_U,
	WCAM_PLL0_CONFIG_CTL_U1, WCAM_PLL0_TEST_CTL, WCAM_PLL0_TEST_CTL_U,
	WCAM_PLL0_TEST_CTL_U1, WCAM_PLL0_TEST_CTL_U2,
};
static uint32_t wcam_pll0_saved[sizeof(wcam_pll0_offsets) / sizeof(wcam_pll0_offsets[0])];

struct wcam_rcg_cfg {
	uint32_t cmd, cfg, saved_cfg, saved_cmd;
};

/* Non-CRM RCGs for SM8650 IFE-lite0 + CSIPHY0/1/2/4 (parent_map_0: 1=PLL0_MAIN 1200M, 2=PLL0_EVEN 600M, 3=PLL0_ODD 400M) */
static struct wcam_rcg_cfg wcam_rcgs[] = {
	{ WCAM_CC_FAST_AHB_CMD,      (1u << 20) | (2u << 8) | 3u,  0, 0 }, /* 300 MHz: PLL0_EVEN / 2 */
	{ WCAM_CC_SLOW_AHB_CMD,      (1u << 20) | (2u << 8) | 14u, 0, 0 }, /*  80 MHz: PLL0_EVEN / 7.5 */
	{ WCAM_CC_IFE_LITE_CMD,      (1u << 20) | (1u << 8) | 4u,  0, 0 }, /* 480 MHz: PLL0_MAIN / 2.5 */
	{ WCAM_CC_IFE_LITE_CSID_CMD, (1u << 20) | (1u << 8) | 4u,  0, 0 }, /* 480 MHz: PLL0_MAIN / 2.5 */
	{ WCAM_CC_CSI0PHYTIMER_CMD,  (1u << 20) | (1u << 8) | 5u,  0, 0 }, /* 400 MHz: PLL0_MAIN / 3 (Tele OV64B40) */
	{ WCAM_CC_CSI1PHYTIMER_CMD,  (1u << 20) | (1u << 8) | 5u,  0, 0 }, /* 400 MHz: PLL0_MAIN / 3 (Main LYT-808) */
	{ WCAM_CC_CSI2PHYTIMER_CMD,  (1u << 20) | (1u << 8) | 5u,  0, 0 }, /* 400 MHz: PLL0_MAIN / 3 (UW IMX581) */
	{ WCAM_CC_CSI4PHYTIMER_CMD,  (1u << 20) | (1u << 8) | 5u,  0, 0 }, /* 400 MHz: PLL0_MAIN / 3 (Front IMX615) */
};
static uint32_t wcam_rcg_changes;

static const uint32_t wcam_branches[] = {
	WCAM_CC_CPAS_AHB_CBCR,
	WCAM_CC_CPAS_FAST_AHB_CBCR,
	WCAM_CC_CORE_AHB_CBCR,
	WCAM_CC_ICP_AHB_CBCR,
	WCAM_CC_CAMNOC_AXI_NRT_CBCR,
	WCAM_CC_CAMNOC_DCD_XO_CBCR,
	WCAM_CC_CAMNOC_XO_CBCR,
	WCAM_CC_QDSS_DEBUG_XO_CBCR,
	WCAM_CC_IFE_LITE_AHB_CBCR,
	WCAM_CC_IFE_LITE_CBCR,
	WCAM_CC_CPAS_IFE_LITE_CBCR,
	WCAM_CC_IFE_LITE_CSID_CBCR,
	WCAM_CC_CSI0PHYTIMER_CBCR,
	WCAM_CC_CSI1PHYTIMER_CBCR,
	WCAM_CC_CSI2PHYTIMER_CBCR,
	WCAM_CC_CSI4PHYTIMER_CBCR,
};
static uint32_t wcam_branches_saved[sizeof(wcam_branches) / sizeof(wcam_branches[0])];
static uint32_t wcam_branch_changes;

/* ---- MMIO & polling helpers ------------------------------------------------------------------------- */

static inline uint32_t
wcam_rd(vm_offset_t base, uint32_t off)
{
	if (base == 0) {
		return 0;
	}
	uint32_t v = *(volatile const uint32_t *)(base + off);
	__builtin_arm_dsb(0xf);
	return v;
}

static inline void
wcam_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	if (base != 0) {
		__builtin_arm_dsb(0xf);
		*(volatile uint32_t *)(base + off) = val;
		__builtin_arm_dsb(0xf);
	}
}

static inline void
wcam_wr64(vm_offset_t base, uint32_t off, uint64_t val)
{
	if (base != 0) {
		__builtin_arm_dsb(0xf);
		*(volatile uint64_t *)(base + off) = val;
		__builtin_arm_dsb(0xf);
	}
}

static bool
wcam_poll(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t expected, uint32_t us)
{
	for (uint32_t i = 0; i <= us; i += 10u) {
		uint32_t v = wcam_rd(base, off);
		if (v != UINT32_MAX && (v & mask) == expected) {
			return true;
		}
		delay_for_interval(10, NSEC_PER_USEC);
	}
	return false;
}

static void
wcam_spin_us(uint32_t us)
{
	uint64_t interval = 0;
	nanoseconds_to_absolutetime((uint64_t)us * NSEC_PER_USEC, &interval);
	uint64_t deadline = mach_absolute_time() + interval;
	while (mach_absolute_time() < deadline) {
	}
}

static bool
wcam_spin_poll(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t expected, uint32_t us)
{
	for (uint32_t i = 0; i <= us; i += 10u) {
		uint32_t v = wcam_rd(base, off);
		if (v != UINT32_MAX && (v & mask) == expected) {
			return true;
		}
		wcam_spin_us(10u);
	}
	return false;
}

static bool
wcam_cbcr_enable(vm_offset_t base, uint32_t off, bool wait_on)
{
	if (base == 0) {
		return false;
	}
	wcam_wr(base, off, wcam_rd(base, off) | 1u);
	if (!wait_on) {
		delay_for_interval(10, NSEC_PER_USEC);
		uint32_t v = wcam_rd(base, off);
		return v != UINT32_MAX && (v & 1u) != 0;
	}
	for (uint32_t i = 0; i < 500u; i++) {
		uint32_t v = wcam_rd(base, off);
		if (v != UINT32_MAX && ((v & (1u << 31)) == 0 || ((v >> 28) & 7u) == 2u)) {
			return true;
		}
		delay_for_interval(10, NSEC_PER_USEC);
	}
	return false;
}

static bool
wcam_rcg_write(vm_offset_t base, uint32_t cmd, uint32_t cfg, uint32_t root_bits)
{
	uint32_t v = wcam_rd(base, cmd);
	if (v == UINT32_MAX || (v & 1u) != 0) {
		return false;
	}
	wcam_wr(base, cmd + 4u, cfg);
	/* Keep the root running until the hardware has latched the new source.
	 * A saved disabled root can otherwise leave UPDATE set after stream-off. */
	wcam_wr(base, cmd, (v & ~3u) | 3u);
	if (!wcam_poll(base, cmd, 1u, 0u, 5000u) || wcam_rd(base, cmd + 4u) != cfg) {
		return false;
	}
	if ((root_bits & 2u) == 0u) {
		wcam_wr(base, cmd, wcam_rd(base, cmd) & ~3u);
	}
	return true;
}

/* ---- DMA buffer allocation (< 36-bit PA, 512-byte aligned, physically contiguous) ------------------- */

static uint32_t
wcam_raw10_stride(uint32_t width)
{
	uint32_t row_bytes = (width * 5u) / 4u;
	return (row_bytes + 15u) & ~15u;
}

static uint32_t
wcam_calc_dma_bytes(uint32_t width, uint32_t height, uint32_t *stride_out)
{
	if (width == 0 || height == 0 || (width & 3u) != 0 || width > 8192u || height > 8192u) {
		return 0;
	}
	uint32_t stride = wcam_raw10_stride(width);
	uint64_t bytes = (uint64_t)stride * (uint64_t)height;
	uint64_t dma = (bytes + 511ULL) & ~511ULL;
	if (dma == 0 || dma > WCAM_SLOT_SIZE) {
		return 0;
	}
	if (stride_out != NULL) {
		*stride_out = stride;
	}
	return (uint32_t)dma;
}

static bool
wcam_buf_alloc(uint32_t slots)
{
	if (slots < 1u || slots > 2u) {
		return false;
	}
	if (wcam_buf_vbase != 0 && wcam_buf_slots >= slots) {
		return true;
	}
	vm_size_t total = (vm_size_t)slots * WCAM_SLOT_SIZE;
	vm_offset_t va = 0;
	if (kmem_alloc_contig(kernel_map, &va, total, PAGE_MASK,
	    (ppnum_t)((1ULL << (36 - PAGE_SHIFT)) - 1u), 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_BSD) != KERN_SUCCESS || va == 0) {
		say("failed to allocate %u x %u MiB contiguous DMA buffer\n",
		    slots, (unsigned)(WCAM_SLOT_SIZE >> 20));
		return false;
	}
	for (uint32_t s = 0; s < slots; s++) {
		vm_offset_t base = va + (vm_offset_t)s * WCAM_SLOT_SIZE;
		uint64_t first = kvtophys(base);
		if (first == 0 || (first & 511u) != 0 || first >= (1ULL << 36) ||
		    WCAM_SLOT_SIZE > (1ULL << 36) - first) {
			kmem_free(kernel_map, va, total);
			say("DMA slot %u PA %#llx outside 36-bit/512B bounds\n", s, (unsigned long long)first);
			return false;
		}
		for (uint32_t off = 0; off < WCAM_SLOT_SIZE; off += PAGE_SIZE) {
			if (kvtophys(base + off) != first + off) {
				kmem_free(kernel_map, va, total);
				say("DMA slot %u non-contiguous at +%#x\n", s, off);
				return false;
			}
		}
		wcam_buf_pbase[s] = first;
	}
	wcam_buf_vbase = va;
	wcam_buf_slots = slots;
	say("DMA buffers allocated: %u slot(s) x %u MiB at pa0=%#llx%s\n",
	    slots, (unsigned)(WCAM_SLOT_SIZE >> 20), (unsigned long long)wcam_buf_pbase[0],
	    slots == 2u ? " (double-buffered)" : "");
	return true;
}

static bool
wcam_pd_buf_alloc(uint32_t slots)
{
	if (slots < 1u || slots > 2u) {
		return false;
	}
	if (wcam_pd_vbase != 0 && wcam_pd_slots >= slots) {
		return true;
	}
	vm_size_t total = (vm_size_t)slots * WCAM_PD_SLOT_SIZE;
	vm_offset_t va = 0;
	if (kmem_alloc_contig(kernel_map, &va, total, PAGE_MASK,
	    (ppnum_t)((1ULL << (36 - PAGE_SHIFT)) - 1u), 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_BSD) != KERN_SUCCESS || va == 0) {
		say("pdaf: failed to allocate %u x %u MiB contiguous PD DMA buffer (non-fatal)\n",
		    slots, (unsigned)(WCAM_PD_SLOT_SIZE >> 20));
		return false;
	}
	uint64_t pbase[2] = { 0, 0 };
	for (uint32_t s = 0; s < slots; s++) {
		vm_offset_t base = va + (vm_offset_t)s * WCAM_PD_SLOT_SIZE;
		uint64_t first = kvtophys(base);
		if (first == 0 || (first & 511u) != 0 || first >= (1ULL << 36) ||
		    WCAM_PD_SLOT_SIZE > (1ULL << 36) - first) {
			kmem_free(kernel_map, va, total);
			say("pdaf: PD DMA slot %u PA %#llx outside 36-bit/512B bounds\n", s, (unsigned long long)first);
			return false;
		}
		for (uint32_t off = 0; off < WCAM_PD_SLOT_SIZE; off += PAGE_SIZE) {
			if (kvtophys(base + off) != first + off) {
				kmem_free(kernel_map, va, total);
				say("pdaf: PD DMA slot %u non-contiguous at +%#x\n", s, off);
				return false;
			}
		}
		pbase[s] = first;
	}
	if (wcam_pd_vbase != 0 && wcam_pd_slots != 0u) {
		kmem_free(kernel_map, wcam_pd_vbase, (vm_size_t)wcam_pd_slots * WCAM_PD_SLOT_SIZE);
	}
	wcam_pd_vbase = va;
	wcam_pd_pbase[0] = pbase[0];
	wcam_pd_pbase[1] = pbase[1];
	wcam_pd_slots = slots;
	say("pdaf: PD DMA buffers allocated: %u slot(s) x %u MiB at pa0=%#llx\n",
	    slots, (unsigned)(WCAM_PD_SLOT_SIZE >> 20), (unsigned long long)wcam_pd_pbase[0]);
	return true;
}

/* ---- Mapping of SM8650 pipeline MMIO regions -------------------------------------------------------- */

static bool
wcam_map_pipeline(void)
{
	if (wcam_cpas == 0) {
		wcam_cpas = ml_io_map(WCAM_CPAS_PHYS, WCAM_CPAS_SIZE);
	}
	if (wcam_camnoc == 0) {
		wcam_camnoc = ml_io_map(WCAM_CAMNOC_PHYS, WCAM_CAMNOC_SIZE);
	}
	if (wcam_csid == 0) {
		wcam_csid = ml_io_map(WCAM_CSID_LITE0_PHYS, WCAM_CSID_LITE0_SIZE);
	}
	if (wcam_phy0 == 0) {
		wcam_phy0 = ml_io_map(WCAM_CSIPHY0_PHYS, WCAM_CSIPHY_SIZE);
	}
	if (wcam_phy1 == 0) {
		wcam_phy1 = ml_io_map(WCAM_CSIPHY1_PHYS, WCAM_CSIPHY_SIZE);
	}
	if (wcam_phy2 == 0) {
		wcam_phy2 = ml_io_map(WCAM_CSIPHY2_PHYS, WCAM_CSIPHY_SIZE);
	}
	if (wcam_phy4 == 0) {
		wcam_phy4 = ml_io_map(WCAM_CSIPHY4_PHYS, WCAM_CSIPHY_SIZE);
	}
	if (wcam_crm == 0) {
		wcam_crm = ml_io_map(WCAM_CRM_PHYS, WCAM_CRM_SIZE);
	}
	if (wcam_smmu == 0 && !wcam_smmu_sync_failed) {
		wcam_smmu = ml_io_map(WCAM_APPS_SMMU_PHYS, WCAM_APPS_SMMU_SIZE);
	}
	if (wcam_cpas == 0 || wcam_camnoc == 0 || wcam_csid == 0 || wcam_phy4 == 0 ||
	    wcam_crm == 0 || wcam_smmu == 0) {
		say("failed to map SM8650 camera MMIO blocks (cpas=%u noc=%u csid=%u phy4=%u crm=%u smmu=%u)\n",
		    wcam_cpas != 0, wcam_camnoc != 0, wcam_csid != 0, wcam_phy4 != 0,
		    wcam_crm != 0, wcam_smmu != 0);
		return false;
	}
	return true;
}

/* ---- SM8650 apps_smmu Stage-1 bypass for SID 0x0800 mask 0x0020 ------------------------------------- */

bool
annibale_waffle_camera_smmu_bank_retained(uint32_t bank)
{
	return wcam_smmu_bank != 0xffu && wcam_smmu_bank == bank;
}

static bool
wcam_smmu_sync(uint32_t cb)
{
	if (wcam_smmu == 0 || wcam_smmu_sync_failed) {
		return false;
	}
	uint32_t sync = cb == 0 ? WCAM_SMMU_TLBGSYNC : cb + WCAM_SMMU_TLBSYNC;
	uint32_t stat = cb == 0 ? WCAM_SMMU_TLBGSTATUS : cb + WCAM_SMMU_TLBSTATUS;
	wcam_wr(wcam_smmu, sync, 0u);
	if (wcam_poll(wcam_smmu, stat, 1u, 0u, 10000u)) {
		return true;
	}
	wcam_smmu_sync_failed = true;
	say("smmu sync timeout cb=%#x\n", cb);
	return false;
}

static bool
wcam_smmu_invalidate(void)
{
	if (wcam_smmu_bank == 0xffu || wcam_smmu_sync_failed) {
		return false;
	}
	wcam_wr(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_TLBIASID, wcam_smmu_bank);
	return wcam_smmu_sync(wcam_smmu_cb_offset);
}

static bool
wcam_smmu_bank_free(uint32_t bank)
{
	return wcam_rd(wcam_smmu, wcam_smmu_page_size + WCAM_SMMU_GR1_CBAR(bank)) == 0u &&
	       wcam_rd(wcam_smmu, wcam_smmu_page_size + WCAM_SMMU_GR1_CBA2R(bank)) == 0u;
}

static bool
wcam_smmu_bank_valid(uint32_t sctlr)
{
	if (wcam_smmu_bank == 0xffu || (wcam_smmu_cbar & ~0xffu) != WCAM_SMMU_CBAR_S1 ||
	    (wcam_smmu_cba2r & 0xffffu) != 1u ||
	    wcam_rd(wcam_smmu, wcam_smmu_page_size + WCAM_SMMU_GR1_CBAR(wcam_smmu_bank)) != wcam_smmu_cbar ||
	    wcam_rd(wcam_smmu, wcam_smmu_page_size + WCAM_SMMU_GR1_CBA2R(wcam_smmu_bank)) != wcam_smmu_cba2r) {
		return false;
	}
	const uint32_t expected[][2] = {
		{ WCAM_SMMU_SCTLR, sctlr },
		{ WCAM_SMMU_ACTLR, 1u },
		{ WCAM_SMMU_TCR2, WCAM_SMMU_S1_BYPASS_TCR2 },
		{ WCAM_SMMU_TCR, WCAM_SMMU_NO_WALKS },
		{ WCAM_SMMU_TTBR0, 0u },
		{ WCAM_SMMU_TTBR0 + 4u, (uint32_t)wcam_smmu_bank << 16 },
		{ WCAM_SMMU_TTBR1, 0u },
		{ WCAM_SMMU_TTBR1 + 4u, (uint32_t)wcam_smmu_bank << 16 },
		{ WCAM_SMMU_MAIR0, 0u },
		{ WCAM_SMMU_MAIR1, 0u },
	};
	for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
		if (wcam_rd(wcam_smmu, wcam_smmu_cb_offset + expected[i][0]) != expected[i][1]) {
			return false;
		}
	}
	return true;
}

static bool
wcam_smmu_scan(uint32_t *free_slot, bool referenced[128])
{
	bzero(referenced, 128u * sizeof(bool));
	*free_slot = UINT32_MAX;
	for (uint32_t i = 0; i < wcam_smmu_stream_count; i++) {
		uint32_t smr = wcam_rd(wcam_smmu, WCAM_SMMU_SMR(i));
		uint32_t s2cr = wcam_rd(wcam_smmu, WCAM_SMMU_S2CR(i));
		if (smr == UINT32_MAX || s2cr == UINT32_MAX) {
			return false;
		}
		if (i == wcam_smmu_slot) {
			continue;
		}
		if ((s2cr & WCAM_SMMU_S2CR_TYPE) == 0u) {
			uint32_t bank = s2cr & 0xffu;
			if (bank >= 128u) {
				return false;
			}
			referenced[bank] = true;
		}
		if ((smr & WCAM_SMMU_SMR_VALID) == 0u) {
			if (*free_slot == UINT32_MAX) {
				*free_slot = i;
			}
			continue;
		}
		/* Reject any existing valid SMR overlapping SID 0x0800 with mask 0x0020 (covers 0x0800 & 0x0820). */
		uint32_t other_mask = (smr >> 16) & 0x7fffu;
		uint32_t combined_mask = other_mask | WCAM_SMMU_MASK_IFE;
		if (((smr ^ WCAM_SMMU_SID_IFE) & 0x7fffu & ~combined_mask) == 0u) {
			say("smmu conflict: existing slot %u smr=%#x overlaps SID %#x/%#x\n",
			    i, smr, WCAM_SMMU_SID_IFE, WCAM_SMMU_MASK_IFE);
			return false;
		}
	}
	return true;
}

static bool
wcam_smmu_route_locked(bool allow, uint32_t *fsr_out)
{
	wcam_smmu_ready = false;
	if (wcam_smmu_slot == 0xffu || (allow && wcam_smmu_sync_failed) ||
	    wcam_rd(wcam_smmu, WCAM_SMMU_SMR(wcam_smmu_slot)) != WCAM_SMMU_SMR_IFE_VAL ||
	    (allow && !wcam_smmu_bank_valid(WCAM_SMMU_S1_BYPASS_SCTLR))) {
		return false;
	}
	uint32_t val = WCAM_SMMU_NSH | (allow ? (uint32_t)wcam_smmu_bank : WCAM_SMMU_FAULT);
	wcam_wr(wcam_smmu, WCAM_SMMU_S2CR(wcam_smmu_slot), val);
	bool done = wcam_rd(wcam_smmu, WCAM_SMMU_S2CR(wcam_smmu_slot)) == val && wcam_smmu_sync(0u);
	if (done && !allow) {
		done = wcam_smmu_bank_valid(WCAM_SMMU_S1_BYPASS_SCTLR);
		if (done) {
			uint32_t fsr = wcam_rd(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_FSR);
			if (fsr_out != NULL) {
				*fsr_out = fsr;
			}
			if ((fsr & WCAM_SMMU_FSR_FAULT) != 0u) {
				say("smmu fault bank=%u fsr=%#x far=%#x:%#x\n", wcam_smmu_bank, fsr,
				    wcam_rd(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_FAR + 4u),
				    wcam_rd(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_FAR));
			}
		}
	}
	wcam_smmu_ready = allow && done;
	return done;
}

static bool
wcam_smmu_release_locked(uint32_t *fsr_out)
{
	if (wcam_smmu_bank == 0xffu && wcam_smmu_slot == 0xffu) {
		return true;
	}
	if (wcam_smmu_slot != 0xffu && !wcam_smmu_route_locked(false, fsr_out)) {
		return false;
	}
	bool referenced[128];
	uint32_t unused_slot;
	if (wcam_smmu_bank == 0xffu || !wcam_smmu_scan(&unused_slot, referenced) ||
	    referenced[wcam_smmu_bank] ||
	    (!wcam_smmu_bank_valid(WCAM_SMMU_S1_BYPASS_SCTLR) && !wcam_smmu_bank_valid(0u))) {
		return false;
	}
	if (wcam_smmu_slot != 0xffu) {
		wcam_wr(wcam_smmu, WCAM_SMMU_SMR(wcam_smmu_slot), 0u);
		if (wcam_rd(wcam_smmu, WCAM_SMMU_SMR(wcam_smmu_slot)) != 0u || !wcam_smmu_sync(0u)) {
			return false;
		}
	}
	wcam_wr(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_SCTLR, 0u);
	if (!wcam_smmu_bank_valid(0u) || !wcam_smmu_invalidate()) {
		return false;
	}
	wcam_smmu_slot = 0xffu;
	wcam_smmu_ready = false;
	return true;
}

static bool
wcam_smmu_release(uint32_t *fsr_out)
{
	if (wcam_smmu == 0) {
		return true;
	}
	annibale_apps_smmu_lock();
	bool ok = wcam_smmu_release_locked(fsr_out);
	annibale_apps_smmu_unlock();
	return ok;
}

static bool
wcam_smmu_configure_locked(void)
{
	if (wcam_smmu_slot != 0xffu) {
		return wcam_smmu_route_locked(true, NULL);
	}
	wcam_smmu_ready = false;
	if (wcam_smmu_sync_failed) {
		return false;
	}
	uint32_t idr0 = wcam_rd(wcam_smmu, WCAM_SMMU_IDR0);
	uint32_t idr1 = wcam_rd(wcam_smmu, WCAM_SMMU_IDR1);
	uint32_t idr2 = wcam_rd(wcam_smmu, WCAM_SMMU_IDR2);
	uint32_t cr0 = wcam_rd(wcam_smmu, WCAM_SMMU_CR0);
	uint32_t streams = idr0 & 0xffu;
	uint32_t banks = idr1 & 0xffu;
	uint32_t first_s1 = (idr1 >> 16) & 0xffu;
	uint32_t pg_size = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
	uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
	if (idr0 == UINT32_MAX || idr1 == UINT32_MAX || idr2 == UINT32_MAX || cr0 == UINT32_MAX ||
	    (idr0 & ((1u << 30) | (1u << 27))) != ((1u << 30) | (1u << 27)) ||
	    (idr2 & (1u << 12)) == 0u || (cr0 & (1u << 3)) != 0u || streams == 0u ||
	    banks < 2u || banks > 128u || first_s1 >= banks - 1u ||
	    (uint64_t)(pages + banks) * pg_size > WCAM_APPS_SMMU_SIZE) {
		say("smmu unsupported idr0=%#x idr1=%#x idr2=%#x cr0=%#x\n", idr0, idr1, idr2, cr0);
		return false;
	}
	if (wcam_smmu_bank != 0xffu && (wcam_smmu_page_size != pg_size ||
	    wcam_smmu_cb_offset != (pages + wcam_smmu_bank) * pg_size ||
	    wcam_smmu_bank < first_s1 || wcam_smmu_bank >= banks - 1u)) {
		return false;
	}
	wcam_smmu_page_size = pg_size;
	wcam_smmu_stream_count = streams;
	bool referenced[128];
	uint32_t slot = UINT32_MAX;
	if (!wcam_smmu_scan(&slot, referenced) || slot == UINT32_MAX) {
		return false;
	}
	uint32_t old_smr = wcam_rd(wcam_smmu, WCAM_SMMU_SMR(slot));
	uint32_t old_s2cr = wcam_rd(wcam_smmu, WCAM_SMMU_S2CR(slot));
	bool initialize = (wcam_smmu_bank == 0xffu);
	if (initialize) {
		for (uint32_t bank = first_s1; bank < banks - 1u; bank++) {
			if (!referenced[bank] && wcam_smmu_bank_free(bank)) {
				wcam_smmu_bank = (uint8_t)bank;
				wcam_smmu_cb_offset = (pages + bank) * pg_size;
				break;
			}
		}
		if (wcam_smmu_bank == 0xffu) {
			return false;
		}
	} else if (referenced[wcam_smmu_bank] || !wcam_smmu_bank_valid(0u)) {
		return false;
	}
	uint32_t gr1 = wcam_smmu_page_size;
	wcam_wr(wcam_smmu, gr1 + WCAM_SMMU_GR1_CBA2R(wcam_smmu_bank), 1u);
	if ((wcam_rd(wcam_smmu, gr1 + WCAM_SMMU_GR1_CBA2R(wcam_smmu_bank)) & 0xffffu) != 1u) {
		return false;
	}
	wcam_wr(wcam_smmu, gr1 + WCAM_SMMU_GR1_CBAR(wcam_smmu_bank), WCAM_SMMU_CBAR_S1);
	wcam_smmu_cbar = wcam_rd(wcam_smmu, gr1 + WCAM_SMMU_GR1_CBAR(wcam_smmu_bank));
	wcam_smmu_cba2r = wcam_rd(wcam_smmu, gr1 + WCAM_SMMU_GR1_CBA2R(wcam_smmu_bank));
	if ((wcam_smmu_cbar & ~0xffu) != WCAM_SMMU_CBAR_S1 || (wcam_smmu_cba2r & 0xffffu) != 1u) {
		return false;
	}
	uint32_t init_sctlr = wcam_rd(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_SCTLR);
	if (init_sctlr == UINT32_MAX || (init_sctlr & 1u) != 0u) {
		return false;
	}
	wcam_wr(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_SCTLR, 0u);
	if (wcam_rd(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_SCTLR) != 0u) {
		return false;
	}
	wcam_wr(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_FSR, WCAM_SMMU_FSR_FAULT);
	if (initialize) {
		wcam_wr(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_TCR2, WCAM_SMMU_S1_BYPASS_TCR2);
		wcam_wr(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_TCR, WCAM_SMMU_NO_WALKS);
		wcam_wr64(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_TTBR0, (uint64_t)wcam_smmu_bank << 48);
		wcam_wr64(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_TTBR1, (uint64_t)wcam_smmu_bank << 48);
		wcam_wr(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_MAIR0, 0u);
		wcam_wr(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_MAIR1, 0u);
		/* SM8650 apps-smmu qcom,actlr = <0x800 0x20 1>: set ACTLR=1 before SCTLR/TLBI. */
		wcam_wr(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_ACTLR, 1u);
	}
	wcam_wr(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_SCTLR, WCAM_SMMU_S1_BYPASS_SCTLR);
	if (!wcam_smmu_bank_valid(WCAM_SMMU_S1_BYPASS_SCTLR) || !wcam_smmu_invalidate() ||
	    wcam_rd(wcam_smmu, WCAM_SMMU_SMR(slot)) != old_smr ||
	    wcam_rd(wcam_smmu, WCAM_SMMU_S2CR(slot)) != old_s2cr) {
		return false;
	}
	wcam_smmu_slot = (uint8_t)slot;
	wcam_wr(wcam_smmu, WCAM_SMMU_S2CR(slot), WCAM_SMMU_FAULT | WCAM_SMMU_NSH);
	if (wcam_rd(wcam_smmu, WCAM_SMMU_S2CR(slot)) != (WCAM_SMMU_FAULT | WCAM_SMMU_NSH)) {
		return false;
	}
	wcam_wr(wcam_smmu, WCAM_SMMU_SMR(slot), WCAM_SMMU_SMR_IFE_VAL);
	if (wcam_rd(wcam_smmu, WCAM_SMMU_SMR(slot)) != WCAM_SMMU_SMR_IFE_VAL ||
	    wcam_rd(wcam_smmu, WCAM_SMMU_S2CR(slot)) != (WCAM_SMMU_FAULT | WCAM_SMMU_NSH) ||
	    !wcam_smmu_sync(0u)) {
		return false;
	}
	bool ok = wcam_smmu_route_locked(true, NULL);
	if (ok) {
		say("smmu S1-bypass active: SID %#x mask %#x -> slot %u bank %u (cbar=%#x)\n",
		    WCAM_SMMU_SID_IFE, WCAM_SMMU_MASK_IFE, wcam_smmu_slot, wcam_smmu_bank, wcam_smmu_cbar);
	}
	return ok;
}

static bool
wcam_smmu_configure(void)
{
	if (wcam_smmu == 0) {
		return false;
	}
	annibale_apps_smmu_lock();
	bool ok = wcam_smmu_configure_locked();
	annibale_apps_smmu_unlock();
	return ok;
}

/* ---- SM8650 LUCID_OLE PLL0 + CAMCC + CAM_CRM v1 clock bring-up -------------------------------------- */

static bool
wcam_pll0_enable(void)
{
	uint32_t mode = wcam_rd(camcc, WCAM_PLL0_MODE);
	uint32_t user = wcam_rd(camcc, WCAM_PLL0_USER_CTL);
	bool rate_ok = (wcam_rd(camcc, WCAM_PLL0_L_VAL) & 0xffffu) == 0x3eu &&
	    (wcam_rd(camcc, WCAM_PLL0_ALPHA_VAL) & 0xffffu) == 0x8000u &&
	    ((user >> 10) & 0xfu) == 1u;
	if ((mode & WCAM_PLL_LOCK) != 0u || (user & WCAM_PLL_VOTE_RUN) != 0u) {
		if (rate_ok && (mode & WCAM_PLL_LOCK) != 0u && (mode & 1u) != 0u) {
			return true;
		}
		say("PLL0 already active with unexpected config (mode=%#x l=%#x alpha=%#x user=%#x)\n",
		    mode, wcam_rd(camcc, WCAM_PLL0_L_VAL), wcam_rd(camcc, WCAM_PLL0_ALPHA_VAL), user);
		return false;
	}
	wcam_pll_changed = true;
	wcam_wr(camcc, WCAM_PLL0_MODE, mode & ~1u);
	wcam_wr(camcc, WCAM_PLL0_OPMODE, 0u);
	/* cam_cc_pll0_config (LUCID_OLE, 1200 MHz VCO; cal_l=0x44, cal_l_ringosc=0x44, l=0x3e) */
	wcam_wr(camcc, WCAM_PLL0_L_VAL, 0x4444003eu);
	wcam_wr(camcc, WCAM_PLL0_ALPHA_VAL, 0x8000u);
	wcam_wr(camcc, WCAM_PLL0_CONFIG_CTL, 0x20485699u);
	wcam_wr(camcc, WCAM_PLL0_CONFIG_CTL_U, 0x00182261u);
	wcam_wr(camcc, WCAM_PLL0_CONFIG_CTL_U1, 0x82aa299cu);
	wcam_wr(camcc, WCAM_PLL0_USER_CTL, 0x00008407u);    /* user_ctl_val | PLL_OUT_MASK(0x7) */
	wcam_wr(camcc, WCAM_PLL0_USER_CTL_U, 0x00000005u);
	wcam_wr(camcc, WCAM_PLL0_TEST_CTL, 0x00000000u);
	wcam_wr(camcc, WCAM_PLL0_TEST_CTL_U, 0x00000003u);
	wcam_wr(camcc, WCAM_PLL0_TEST_CTL_U1, 0x00009000u);
	wcam_wr(camcc, WCAM_PLL0_TEST_CTL_U2, 0x00000034u);
	wcam_wr(camcc, WCAM_PLL0_MODE, (mode & ~1u) | 4u);  /* PLL_RESET_N */
	wcam_wr(camcc, WCAM_PLL0_OPMODE, 1u);               /* PLL_RUN */
	if (!wcam_poll(camcc, WCAM_PLL0_MODE, WCAM_PLL_LOCK, WCAM_PLL_LOCK, 5000u)) {
		say("PLL0 lock timeout: mode=%#x state=%#x\n",
		    wcam_rd(camcc, WCAM_PLL0_MODE), wcam_rd(camcc, WCAM_PLL0_STATE));
		return false;
	}
	wcam_wr(camcc, WCAM_PLL0_MODE, wcam_rd(camcc, WCAM_PLL0_MODE) | 1u); /* PLL_OUTCTRL */
	return true;
}

/* Scan CRM v1 VCD 7 (cphy_rx) LUT levels 1..7 for >= 400 MHz (or >= 266 MHz fallback). */
static uint32_t
wcam_crm_rx_level(void)
{
	uint64_t prev = 0;
	uint32_t best = 0;
	for (uint32_t lvl = 1u; lvl <= 7u; lvl++) {
		uint32_t cfg = wcam_rd(wcam_crm, WCAM_CRM_C_CFG_RCGR(WCAM_CRM_RX_VCD, lvl));
		uint32_t lut = wcam_rd(wcam_crm, WCAM_CRM_C_PLL_L_LUT(WCAM_CRM_RX_VCD, lvl));
		if (cfg == UINT32_MAX || lut == UINT32_MAX) {
			break;
		}
		uint32_t src = (cfg >> 8) & 7u;
		uint32_t hid = cfg & 0x1fu;
		uint32_t lval = lut & 0xffu;
		uint32_t alpha = lut >> 16;
		uint64_t parent = 19200000ULL;
		if (src == 1u) {
			parent = lval != 0u ? (19200000ULL * lval + ((19200000ULL * alpha) >> 16)) : 1200000000ULL;
		} else if (src == 2u) {
			parent = 600000000ULL;
		} else if (src == 3u) {
			parent = 400000000ULL;
		}
		uint64_t rate = (parent * 2ULL) / (uint64_t)(hid + 1u);
		if (rate <= prev) {
			break;
		}
		if (rate >= 266666666ULL) {
			best = lvl;
			if (rate >= 400000000ULL) {
				return lvl;
			}
		}
		prev = rate;
	}
	return best;
}

static bool
wcam_crm_vote(uint32_t act_off, uint32_t slp_off, uint32_t wak_off,
    uint32_t irq_st, uint32_t irq_clr, uint32_t irq_en,
    uint32_t active, uint32_t sleep, uint32_t wake)
{
	if (wcam_crm_failed) {
		return false;
	}
	wcam_wr(wcam_crm, irq_clr, 1u);
	if (!wcam_poll(wcam_crm, irq_st, 1u, 0u, 5000u)) {
		return false;
	}
	wcam_wr(wcam_crm, irq_en, 1u);
	wcam_wr(wcam_crm, act_off, active);
	if (!wcam_poll(wcam_crm, irq_st, 1u, 1u, 100000u)) {
		wcam_crm_failed = true;
		say("CRM active vote timeout off=%#x val=%#x irq=%#x\n",
		    act_off, active, wcam_rd(wcam_crm, irq_st));
		return false;
	}
	wcam_wr(wcam_crm, irq_clr, 1u);
	wcam_wr(wcam_crm, slp_off, sleep);
	wcam_wr(wcam_crm, wak_off, wake);
	return true;
}

static bool
wcam_clocks_up_for(bool high_bw)
{
	if (wcam_clocks_owned) {
		return !wcam_crm_failed && !wcam_rcg_restore_failed;
	}
	/* 1. RPMh power domains + interconnect BCM votes (automatic for high-bandwidth >500 MHz pclk) */
	if (!annibale_rpmh_arc_vote("mmcx.lvl", ANNIBALE_RPMPD_LEVEL_NOM) ||
	    !annibale_rpmh_arc_vote("mxc.lvl", ANNIBALE_RPMPD_LEVEL_NOM)) {
		say("RPMh MMCX/MXC nominal vote failed\n");
		return false;
	}
	if (wcam_boot_bcm != 0u || high_bw) {
		(void)annibale_rpmh_bcm_vote("MM1", 0u, 0x00004001u);
		(void)annibale_rpmh_bcm_vote("MM0", 2100ULL * 1000000ULL, 0u);
		(void)annibale_rpmh_bcm_vote("SH1", 0u, 0x00004001u);
		(void)annibale_rpmh_bcm_vote("SH0", 2100ULL * 1000000ULL, 0u);
		(void)annibale_rpmh_bcm_vote("MC0", 2100ULL * 1000000ULL, 0u);
		(void)annibale_rpmh_bcm_vote("ACV", 0u, (0x8u << 14) | 0x8u);
	}

	/* 2. GCC camera AHB / XO / QMIP */
	bool ahb_ok = wcam_cbcr_enable(gcc, GCC_CAMERA_AHB_CBCR, false);
	bool xo_ok = wcam_cbcr_enable(gcc, GCC_CAMERA_XO_CBCR, true);
	(void)wcam_cbcr_enable(gcc, WCAM_GCC_QMIP_NRT_AHB_CBCR, false);
	(void)wcam_cbcr_enable(gcc, WCAM_GCC_QMIP_RT_AHB_CBCR, false);
	if (!ahb_ok || !xo_ok) {
		say("GCC camera AHB/XO failed (ahb=%#x xo=%#x)\n",
		    wcam_rd(gcc, GCC_CAMERA_AHB_CBCR), wcam_rd(gcc, GCC_CAMERA_XO_CBCR));
		return false;
	}

	/* 3. CAMCC critical AO branches & Titan Top GDSC */
	(void)wcam_cbcr_enable(camcc, WCAM_CC_GDSC_CBCR, false);
	(void)wcam_rcg_write(camcc, WCAM_CC_XO_CMD, 1u, 2u);
	(void)wcam_rcg_write(camcc, WCAM_CC_SLEEP_CMD, 1u, 2u);
	(void)wcam_cbcr_enable(camcc, WCAM_CC_SLEEP_CBCR, true);
	(void)wcam_cbcr_enable(camcc, WCAM_CC_DRV_XO_CBCR, false);
	(void)wcam_cbcr_enable(camcc, WCAM_CC_DRV_AHB_CBCR, false);
	if (!gdsc_on()) {
		return false;
	}

	/* 4. Enable GCC HF/SF AXI after TITAN_TOP GDSC */
	bool hf_ok = wcam_cbcr_enable(gcc, WCAM_GCC_HF_AXI_CBCR, false);
	bool sf_ok = wcam_cbcr_enable(gcc, WCAM_GCC_SF_AXI_CBCR, false);
	say("GCC AXI hf=%#x(%u) sf=%#x(%u)\n",
	    wcam_rd(gcc, WCAM_GCC_HF_AXI_CBCR), hf_ok ? 1u : 0u,
	    wcam_rd(gcc, WCAM_GCC_SF_AXI_CBCR), sf_ok ? 1u : 0u);

	/* 5. Snapshot PLL0, RCGs, branches before mutating */
	for (size_t i = 0; i < sizeof(wcam_pll0_offsets) / sizeof(wcam_pll0_offsets[0]); i++) {
		wcam_pll0_saved[i] = wcam_rd(camcc, wcam_pll0_offsets[i]);
		if (wcam_pll0_saved[i] == UINT32_MAX) {
			return false;
		}
	}
	for (size_t i = 0; i < sizeof(wcam_rcgs) / sizeof(wcam_rcgs[0]); i++) {
		wcam_rcgs[i].saved_cfg = wcam_rd(camcc, wcam_rcgs[i].cmd + 4u);
		wcam_rcgs[i].saved_cmd = wcam_rd(camcc, wcam_rcgs[i].cmd);
		if (wcam_rcgs[i].saved_cfg == UINT32_MAX || wcam_rcgs[i].saved_cmd == UINT32_MAX ||
		    (wcam_rcgs[i].saved_cmd & 1u) != 0u) {
			say("RCG +%#x unavailable before start (cmd=%#x cfg=%#x)\n",
			    wcam_rcgs[i].cmd, wcam_rcgs[i].saved_cmd, wcam_rcgs[i].saved_cfg);
			return false;
		}
	}
	for (size_t i = 0; i < sizeof(wcam_branches) / sizeof(wcam_branches[0]); i++) {
		wcam_branches_saved[i] = wcam_rd(camcc, wcam_branches[i]);
		if (wcam_branches_saved[i] == UINT32_MAX) {
			return false;
		}
	}

	uint32_t crm_en = wcam_rd(wcam_crm, WCAM_CRM_ENABLE);
	uint32_t crm_cfg = wcam_rd(wcam_crm, WCAM_CRM_CFG_PARAM_1);
	wcam_crm_active = (crm_en != 0u && crm_en != UINT32_MAX &&
	    crm_cfg != UINT32_MAX &&
	    ((crm_cfg >> 8) & 0xfu) > WCAM_CRM_RX_VCD &&
	    ((crm_cfg >> 24) & 0xfu) > 0u);
	if (wcam_crm_active) {
		wcam_crm_rx_saved[0] = wcam_rd(wcam_crm, WCAM_CRM_RX_ACTIVE) & 7u;
		wcam_crm_rx_saved[1] = wcam_rd(wcam_crm, WCAM_CRM_RX_SLEEP) & 7u;
		wcam_crm_rx_saved[2] = wcam_rd(wcam_crm, WCAM_CRM_RX_WAKE) & 7u;
		wcam_crm_rt_saved[0] = wcam_rd(wcam_crm, WCAM_CRM_RT_ACTIVE) & ~(1u << 31);
		wcam_crm_rt_saved[1] = wcam_rd(wcam_crm, WCAM_CRM_RT_SLEEP) & ~(1u << 31);
		wcam_crm_rt_saved[2] = wcam_rd(wcam_crm, WCAM_CRM_RT_WAKE) & ~(1u << 31);
		for (uint32_t i = 0; i < 3u; i++) {
			if (wcam_crm_rt_saved[i] == 0u) {
				wcam_crm_rt_saved[i] = 0x60000000u;
			}
		}
		wcam_crm_rx_irq_saved = wcam_rd(wcam_crm, WCAM_CRM_RX_IRQ_ENABLE);
		wcam_crm_rt_irq_saved = wcam_rd(wcam_crm, WCAM_CRM_RT_IRQ_ENABLE);
	}

	wcam_clocks_owned = true;
	wcam_rcg_changes = 0;
	wcam_branch_changes = 0;
	wcam_crm_changes = 0;

	/* 6. Lock LUCID_OLE PLL0 @ 1200 MHz and program non-CRM RCGs */
	if (!wcam_pll0_enable()) {
		return false;
	}
	for (size_t i = 0; i < sizeof(wcam_rcgs) / sizeof(wcam_rcgs[0]); i++) {
		wcam_rcg_changes = (uint32_t)i + 1u;
		uint32_t cfg = (wcam_rcgs[i].saved_cfg & ~WCAM_RCG_FIELDS) | wcam_rcgs[i].cfg;
		if (!wcam_rcg_write(camcc, wcam_rcgs[i].cmd, cfg, 2u)) {
			say("RCG +%#x update failed\n", wcam_rcgs[i].cmd);
			return false;
		}
	}

	/* 7. CRM v1 votes for cphy_rx (VCD 7) & camnoc_axi_rt (BW node 0), or direct RCG fallback */
	if (wcam_crm_active) {
		uint32_t lvl = wcam_crm_rx_level();
		if (lvl == 0u) {
			lvl = 1u;
		}
		wcam_crm_changes |= 1u;
		if (!wcam_crm_vote(WCAM_CRM_RX_ACTIVE, WCAM_CRM_RX_SLEEP, WCAM_CRM_RX_WAKE,
		    WCAM_CRM_RX_IRQ_STATUS, WCAM_CRM_RX_IRQ_CLEAR, WCAM_CRM_RX_IRQ_ENABLE,
		    lvl, lvl, lvl)) {
			return false;
		}
		uint32_t rt_mhz = (high_bw && wcam_boot_rt_mhz < 400u) ? 400u : wcam_boot_rt_mhz;
		if (rt_mhz < 200u) {
			rt_mhz = 200u;
		} else if (rt_mhz > 400u) {
			rt_mhz = 400u;
		}
		uint32_t bw = 0x60000000u | rt_mhz;
		wcam_crm_changes |= 2u;
		if (!wcam_crm_vote(WCAM_CRM_RT_ACTIVE, WCAM_CRM_RT_SLEEP, WCAM_CRM_RT_WAKE,
		    WCAM_CRM_RT_IRQ_STATUS, WCAM_CRM_RT_IRQ_CLEAR, WCAM_CRM_RT_IRQ_ENABLE,
		    bw | (1u << 31), bw, bw)) {
			return false;
		}
		say("CRM v1 votes OK (en=%#x cfg=%#x rx_lvl=%u rt_mhz=%u high_bw=%u)\n",
		    crm_en, crm_cfg, lvl, rt_mhz, high_bw ? 1u : 0u);
	} else {
		say("CRM v1 inactive (en=%#x cfg=%#x): programming CPHY_RX & CAMNOC_RT RCGs directly\n",
		    crm_en, crm_cfg);
		/* CPHY_RX 400 MHz = PLL0_MAIN(1) / 3; CAMNOC_AXI_RT 400 MHz (high_bw) or 300 MHz */
		(void)wcam_rcg_write(camcc, WCAM_CC_CPHY_RX_CMD, (1u << 20) | (1u << 8) | 5u, 2u);
		(void)wcam_rcg_write(camcc, WCAM_CC_CAMNOC_AXI_RT_CMD,
		    high_bw ? ((1u << 20) | (1u << 8) | 5u) : ((1u << 20) | (2u << 8) | 3u), 2u);
	}

	/* 8. Enable non-CRM branches + ensure CRM-parented branches are unhalted */
	for (size_t i = 0; i < sizeof(wcam_branches) / sizeof(wcam_branches[0]); i++) {
		wcam_branch_changes = (uint32_t)i + 1u;
		if (!wcam_cbcr_enable(camcc, wcam_branches[i], true)) {
			say("branch +%#x did not enable (%#x)\n",
			    wcam_branches[i], wcam_rd(camcc, wcam_branches[i]));
			return false;
		}
	}
	(void)wcam_cbcr_enable(camcc, WCAM_CC_CAMNOC_AXI_RT_CBCR, false);
	(void)wcam_cbcr_enable(camcc, WCAM_CC_IFE_LITE_CPHY_RX_CBCR, false);
	(void)wcam_cbcr_enable(camcc, WCAM_CC_CSIPHY0_CBCR, false);
	(void)wcam_cbcr_enable(camcc, WCAM_CC_CSIPHY1_CBCR, false);
	(void)wcam_cbcr_enable(camcc, WCAM_CC_CSIPHY2_CBCR, false);
	(void)wcam_cbcr_enable(camcc, WCAM_CC_CSIPHY4_CBCR, false);
	wcam_csid_clks_on = true;
	return true;
}

static bool
wcam_clocks_up(void)
{
	return wcam_clocks_up_for(false);
}

static bool
wcam_clocks_down(void)
{
	if (!wcam_clocks_owned) {
		return true;
	}
	if (wcam_crm_failed || wcam_rcg_restore_failed) {
		return false;
	}
	if ((wcam_crm_changes & 2u) != 0u) {
		if (!wcam_crm_vote(WCAM_CRM_RT_ACTIVE, WCAM_CRM_RT_SLEEP, WCAM_CRM_RT_WAKE,
		    WCAM_CRM_RT_IRQ_STATUS, WCAM_CRM_RT_IRQ_CLEAR, WCAM_CRM_RT_IRQ_ENABLE,
		    wcam_crm_rt_saved[0] | (1u << 31), wcam_crm_rt_saved[1], wcam_crm_rt_saved[2])) {
			return false;
		}
		wcam_wr(wcam_crm, WCAM_CRM_RT_IRQ_ENABLE, wcam_crm_rt_irq_saved);
		wcam_crm_changes &= ~2u;
	}
	if ((wcam_crm_changes & 1u) != 0u) {
		if (!wcam_crm_vote(WCAM_CRM_RX_ACTIVE, WCAM_CRM_RX_SLEEP, WCAM_CRM_RX_WAKE,
		    WCAM_CRM_RX_IRQ_STATUS, WCAM_CRM_RX_IRQ_CLEAR, WCAM_CRM_RX_IRQ_ENABLE,
		    wcam_crm_rx_saved[0], wcam_crm_rx_saved[1], wcam_crm_rx_saved[2])) {
			return false;
		}
		wcam_wr(wcam_crm, WCAM_CRM_RX_IRQ_ENABLE, wcam_crm_rx_irq_saved);
		wcam_crm_changes &= ~1u;
	}
	for (uint32_t i = 0; i < wcam_branch_changes; i++) {
		wcam_wr(camcc, wcam_branches[i], wcam_rd(camcc, wcam_branches[i]) & ~1u);
	}
	while (wcam_rcg_changes != 0u) {
		struct wcam_rcg_cfg *r = &wcam_rcgs[wcam_rcg_changes - 1u];
		if (!wcam_rcg_write(camcc, r->cmd, r->saved_cfg, r->saved_cmd)) {
			wcam_rcg_restore_failed = true;
			say("RCG +%#x restore failed (cmd=%#x cfg=%#x)\n", r->cmd,
			    wcam_rd(camcc, r->cmd), wcam_rd(camcc, r->cmd + 4u));
			return false;
		}
		wcam_rcg_changes--;
	}
	if (wcam_pll_changed) {
		wcam_wr(camcc, WCAM_PLL0_MODE, wcam_rd(camcc, WCAM_PLL0_MODE) & ~1u);
		wcam_wr(camcc, WCAM_PLL0_OPMODE, 0u);
		for (size_t i = 2; i < sizeof(wcam_pll0_offsets) / sizeof(wcam_pll0_offsets[0]); i++) {
			wcam_wr(camcc, wcam_pll0_offsets[i], wcam_pll0_saved[i]);
		}
		wcam_wr(camcc, WCAM_PLL0_OPMODE, wcam_pll0_saved[1]);
		wcam_wr(camcc, WCAM_PLL0_MODE, wcam_pll0_saved[0]);
		wcam_pll_changed = false;
	}
	for (uint32_t i = 0; i < wcam_branch_changes; i++) {
		wcam_wr(camcc, wcam_branches[i], wcam_branches_saved[i]);
	}
	wcam_branch_changes = 0;
	wcam_csid_clks_on = false;
	wcam_clocks_owned = false;
	return true;
}

/* ---- SM8650 CPAS AON mux + QChannel handshake (with ICP errata) + CAMNOC RT3 QoS -------------------- */

static bool
wcam_cpas_setup(void)
{
	wcam_cached_cpas_ver = wcam_rd(wcam_cpas, WCAM_CPAS_HW_VERSION);
	uint32_t cap = wcam_rd(wcam_cpas, WCAM_CPAS_HW_CAPABILITY);
	if (wcam_cached_cpas_ver == 0u || wcam_cached_cpas_ver == UINT32_MAX) {
		say("CPAS unreadable (%#x)\n", wcam_cached_cpas_ver);
		return false;
	}

	/* Select MainCamera over AON for CSIPHY4 + MCLK4 (aon-camera-id = 0, offset 0x1e0). */
	wcam_aon_saved = wcam_rd(wcam_cpas, WCAM_CPAS_AON_CAM_SEL0);
	wcam_wr(wcam_cpas, WCAM_CPAS_AON_CAM_SEL0, wcam_aon_saved & ~WCAM_CPAS_AON_CAM_MASK);
	wcam_aon_switched = true;

	/* cpastop_v880_100 errata: enable cam_cc_icp_clk around QChannel active handshake. */
	uint32_t icp_saved = wcam_rd(camcc, WCAM_CC_ICP_CBCR);
	(void)wcam_rcg_write(camcc, WCAM_CC_ICP_CMD, (1u << 20) | (3u << 8) | 1u, 2u); /* 400 MHz PLL0_ODD */
	(void)wcam_cbcr_enable(camcc, WCAM_CC_ICP_CBCR, false);

	wcam_wr(wcam_cpas, WCAM_CPAS_QCH_CTRL, 1u);
	bool qch_ok = wcam_poll(wcam_cpas, WCAM_CPAS_QCH_STATUS, 1u, 1u, 20000u);
	if ((icp_saved & 1u) == 0u) {
		wcam_wr(camcc, WCAM_CC_ICP_CBCR, icp_saved);
	}

	/* Direct HLOS CAMNOC QoS for RT3-IFE_PDAF_LINEAR_IFELITE (cpastop_v880_100.h). */
	wcam_wr(wcam_camnoc, WCAM_NOC_RT3_PRIO_LOW,  0x65555544u);
	wcam_wr(wcam_camnoc, WCAM_NOC_RT3_PRIO_HIGH, 0x66666666u);
	wcam_wr(wcam_camnoc, WCAM_NOC_RT3_URGENCY,   0x00001c40u);
	wcam_wr(wcam_camnoc, WCAM_NOC_RT3_DANGER_LUT, 0xffffff00u);
	wcam_wr(wcam_camnoc, WCAM_NOC_RT3_SAFE_LUT,  0x0000000fu);

	say("CPAS ver=%#x cap=%#x aon_sel=%#x->%#x qch=%u(%#x/%#x) noc_rt3=%#x\n",
	    wcam_cached_cpas_ver, cap, wcam_aon_saved, wcam_rd(wcam_cpas, WCAM_CPAS_AON_CAM_SEL0),
	    qch_ok ? 1u : 0u, wcam_rd(wcam_cpas, WCAM_CPAS_QCH_CTRL),
	    wcam_rd(wcam_cpas, WCAM_CPAS_QCH_STATUS), wcam_rd(wcam_camnoc, WCAM_NOC_RT3_PRIO_LOW));
	return true;
}

static void
wcam_cpas_teardown(void)
{
	if (wcam_aon_switched && wcam_cpas != 0) {
		wcam_wr(wcam_cpas, WCAM_CPAS_AON_CAM_SEL0, wcam_aon_saved);
		wcam_aon_switched = false;
	}
}

/* ---- SM8650 CSIPHY4 v2.2.0 4-lane D-PHY (cam_csiphy_2_2_0_hwreg.h) ---------------------------------- */

struct wcam_phy_reg {
	uint16_t off;
	uint8_t val;
	uint8_t param;      /* 1=default, 4=settle_lo, 64=skew_cal(0 when disabled) */
	uint16_t delay_us;
};

static const struct wcam_phy_reg wcam_csiphy_2_2_0_2ph[] = {
	/* Clock lane (0x0e00) + Data lanes 0..3 (0x0000, 0x0400, 0x0800, 0x0c00) analog init */
	{ 0x0e94, 0x00, 1u, 0u },   { 0x0ea0, 0x00, 1u, 0u }, { 0x0e90, 0x0f, 1u, 0u },
	{ 0x0e98, 0x08, 1u, 0u },   { 0x0e94, 0x07, 1u, 209u },
	{ 0x0094, 0x00, 1u, 0u },   { 0x00a0, 0x00, 1u, 0u }, { 0x0090, 0x0f, 1u, 0u },
	{ 0x0098, 0x08, 1u, 0u },   { 0x0094, 0x07, 1u, 209u },
	{ 0x0494, 0x00, 1u, 0u },   { 0x04a0, 0x00, 1u, 0u }, { 0x0490, 0x0f, 1u, 0u },
	{ 0x0498, 0x08, 1u, 0u },   { 0x0494, 0x07, 1u, 209u },
	{ 0x0894, 0x00, 1u, 0u },   { 0x08a0, 0x00, 1u, 0u }, { 0x0890, 0x0f, 1u, 0u },
	{ 0x0898, 0x08, 1u, 0u },   { 0x0894, 0x07, 1u, 209u },
	{ 0x0c94, 0x00, 1u, 0u },   { 0x0ca0, 0x00, 1u, 0u }, { 0x0c90, 0x0f, 1u, 0u },
	{ 0x0c98, 0x08, 1u, 0u },   { 0x0c94, 0x07, 1u, 209u },
	/* Clock lane digital config */
	{ 0x0e30, 0x00, 1u, 0u },   { 0x0e28, 0x04, 1u, 0u }, { 0x0e00, 0x80, 1u, 0u },
	{ 0x0e0c, 0xff, 1u, 0u },   { 0x0e38, 0x1f, 1u, 0u }, { 0x0e2c, 0x01, 1u, 0u },
	{ 0x0e34, 0x0f, 1u, 0u },   { 0x0e1c, 0x0a, 1u, 0u }, { 0x0e14, 0x60, 1u, 0u },
	{ 0x0e3c, 0xb8, 1u, 0u },   { 0x0e04, 0x0c, 1u, 0u }, { 0x0e20, 0x00, 1u, 0u },
	{ 0x0e08, 0x19, 4u, 0u },   { 0x0e10, 0x52, 1u, 0u },
	/* Data lane 0 (v2.2.0 uses 0x8e at +0x00, NOT 0x8c) */
	{ 0x0030, 0x00, 1u, 0u },   { 0x0000, 0x8e, 1u, 0u }, { 0x0038, 0xfe, 1u, 0u },
	{ 0x002c, 0x01, 1u, 0u },   { 0x0034, 0x0f, 1u, 0u }, { 0x001c, 0x0a, 1u, 0u },
	{ 0x0014, 0x60, 1u, 0u },   { 0x003c, 0xb8, 1u, 0u }, { 0x0004, 0x0c, 1u, 0u },
	{ 0x0020, 0x00, 1u, 0u },   { 0x0008, 0x19, 4u, 0u }, { 0x0010, 0x52, 1u, 0u },
	/* Data lane 1 */
	{ 0x0430, 0x00, 1u, 0u },   { 0x0400, 0x8e, 1u, 0u }, { 0x0438, 0xfe, 1u, 0u },
	{ 0x042c, 0x01, 1u, 0u },   { 0x0434, 0x0f, 1u, 0u }, { 0x041c, 0x0a, 1u, 0u },
	{ 0x0414, 0x60, 1u, 0u },   { 0x043c, 0xb8, 1u, 0u }, { 0x0404, 0x0c, 1u, 0u },
	{ 0x0420, 0x00, 1u, 0u },   { 0x0408, 0x19, 4u, 0u }, { 0x0410, 0x52, 1u, 0u },
	/* Data lane 2 */
	{ 0x0830, 0x00, 1u, 0u },   { 0x0800, 0x8e, 1u, 0u }, { 0x0838, 0xfe, 1u, 0u },
	{ 0x082c, 0x01, 1u, 0u },   { 0x0834, 0x0f, 1u, 0u }, { 0x081c, 0x0a, 1u, 0u },
	{ 0x0814, 0x60, 1u, 0u },   { 0x083c, 0xb8, 1u, 0u }, { 0x0804, 0x0c, 1u, 0u },
	{ 0x0820, 0x00, 1u, 0u },   { 0x0808, 0x19, 4u, 0u }, { 0x0810, 0x52, 1u, 0u },
	/* Data lane 3 */
	{ 0x0c30, 0x00, 1u, 0u },   { 0x0c00, 0x8e, 1u, 0u }, { 0x0c38, 0xfe, 1u, 0u },
	{ 0x0c2c, 0x01, 1u, 0u },   { 0x0c34, 0x0f, 1u, 0u }, { 0x0c1c, 0x0a, 1u, 0u },
	{ 0x0c14, 0x60, 1u, 0u },   { 0x0c3c, 0xb8, 1u, 0u }, { 0x0c04, 0x0c, 1u, 0u },
	{ 0x0c20, 0x00, 1u, 0u },   { 0x0c08, 0x19, 4u, 0u }, { 0x0c10, 0x52, 1u, 0u },
	/* Skew calibration disabled (written 0 when mipi_flags == 0) */
	{ 0x0094, 0xd7, 64u, 0u },  { 0x005c, 0x04, 64u, 0u }, { 0x0060, 0xbd, 64u, 0u }, { 0x0064, 0x7f, 64u, 0u },
	{ 0x0494, 0xd7, 64u, 0u },  { 0x045c, 0x04, 64u, 0u }, { 0x0460, 0xbd, 64u, 0u }, { 0x0464, 0x7f, 64u, 0u },
	{ 0x0894, 0xd7, 64u, 0u },  { 0x085c, 0x04, 64u, 0u }, { 0x0860, 0xbd, 64u, 0u }, { 0x0864, 0x7f, 64u, 0u },
	{ 0x0c94, 0xd7, 64u, 0u },  { 0x0c5c, 0x04, 64u, 0u }, { 0x0c60, 0xbd, 64u, 0u }, { 0x0c64, 0x7f, 64u, 0u },
};

/* CSIPHY 2.2.0 enhance (SM8650 cam_csiphy_2_2_0_hwreg_enhance.h), three trios.
 * Rate buckets match OnePlus 12 official SM8650 CSIPHY v2.2.0 enhance tables:
 *   -  <= 700 Msps   (LYT808 mode 7: 300 Msps)           0x78=0x58 0x6c=0x05 0x8c=0x37 0x70=0x00 +0x14=0x20
 *   - 701..850 Msps  (800 Msps)                          0x78=0x58 0x6c=0x05 0x8c=0x37 0x70=0x03 +0x14=0x09
 *   - 851..1000 Msps (900-1000 Msps)                     0x78=0x58 0x6c=0x07 0x8c=0x37 0x70=0x03 +0x14=0x09
 *   - 1001..1500 Msps (OV64B40 1050, IMX581 1287.5 Msps) 0x78=0x45 0x6c=0x05 0x8c=0x37 0x70=0x03 +0x14=0x09
 *   - 1501..1750 Msps (1.7 Gsps)                         0x78=0x2e 0x6c=0x05 0x8c=0x37 0x70=0x03 +0x14=0x09
 *   - 1751..2000 Msps (2.0 Gsps)                         0x78=0x2e 0x6c=0x05 0x8c=0x37 0x70=0x03 +0x14=0x00
 *   - 2001..2100 Msps (LYT808 modes 21/2/3/4/26: 2003.2) 0x78=0x20 0x6c=0x05 0x8c=0x37 0x70=0x03 +0x14=0x00
 *   - > 2100 Msps    (2.35-2.5 Gsps high-loss eq)        0x78=0x20 0x6c=0x07 0x8c=0xf0 0x70=0x03 +0x14=0x00
 * Boot-arg waffle_cam_cphy_hl=1 selects short/high-loss equalization (0x6c=0x07, 0x8c=0xf0) above 700 Msps. */
static void
wcam_cphy_program(vm_offset_t base, uint32_t settle, uint32_t symbol_rate_msps)
{
	struct wcam_cphy_reg { uint16_t offset, value; };
	static const struct wcam_cphy_reg common[] = {
		{4,0}, {0xe4,0}, {0xe8,127}, {0xec,127}, {0x18,62}, {0x1c,65},
		{0x20,65}, {0x24,127}, {0x28,0}, {0x2c,0}, {0x64,1}, {0x44,0xb2},
		{0x110,0x35}, {0xbc,0xd0}, {0x54,0}, {0x40,0}, {0x60,0xa8}, {0x84,0}, {0x90,2}
	};
	static const struct wcam_cphy_reg afe_700[] = {
		{0x68,0xf1}, {0x94,1}, {0x78,0x58}, {0x88,0x20},
		{0x6c,5}, {0x8c,0x37}, {0x70,0}, {0x74,3}
	};
	static const struct wcam_cphy_reg afe_800[] = {
		{0x68,0xf1}, {0x94,1}, {0x78,0x58}, {0x88,0x20},
		{0x6c,5}, {0x8c,0x37}, {0x70,3}, {0x74,3}
	};
	static const struct wcam_cphy_reg afe_1p0g[] = {
		{0x68,0xf1}, {0x94,1}, {0x78,0x58}, {0x88,0x20},
		{0x6c,7}, {0x8c,0x37}, {0x70,3}, {0x74,3}
	};
	static const struct wcam_cphy_reg afe_1p5g[] = {
		{0x68,0xf1}, {0x94,1}, {0x78,0x45}, {0x88,0x20},
		{0x6c,5}, {0x8c,0x37}, {0x70,3}, {0x74,3}
	};
	static const struct wcam_cphy_reg afe_2p0g[] = {
		{0x68,0xf1}, {0x94,1}, {0x78,0x2e}, {0x88,0x20},
		{0x6c,5}, {0x8c,0x37}, {0x70,3}, {0x74,3}
	};
	static const struct wcam_cphy_reg afe_2p1g[] = {
		{0x68,0xf1}, {0x94,1}, {0x78,0x20}, {0x88,0x20},
		{0x6c,5}, {0x8c,0x37}, {0x70,3}, {0x74,3}
	};
	static const struct wcam_cphy_reg afe_2p5g[] = {
		{0x68,0xf1}, {0x94,1}, {0x78,0x20}, {0x88,0x20},
		{0x6c,7}, {0x8c,0xf0}, {0x70,3}, {0x74,3}
	};
	uint32_t cphy_hl = 0u;
	(void)PE_parse_boot_argn("waffle_cam_cphy_hl", &cphy_hl, sizeof(cphy_hl));
	const struct wcam_cphy_reg *afe = afe_700;
	size_t afe_len = sizeof(afe_700) / sizeof(afe_700[0]);
	uint32_t reg14 = 0x20u;
	if (symbol_rate_msps > 2100u) {
		afe = afe_2p5g;
		afe_len = sizeof(afe_2p5g) / sizeof(afe_2p5g[0]);
		reg14 = 0x00u;
	} else if (symbol_rate_msps > 2000u) {
		afe = afe_2p1g;
		afe_len = sizeof(afe_2p1g) / sizeof(afe_2p1g[0]);
		reg14 = 0x00u;
	} else if (symbol_rate_msps > 1750u) {
		afe = afe_2p0g;
		afe_len = sizeof(afe_2p0g) / sizeof(afe_2p0g[0]);
		reg14 = 0x00u;
	} else if (symbol_rate_msps > 1500u) {
		afe = afe_2p0g;
		afe_len = sizeof(afe_2p0g) / sizeof(afe_2p0g[0]);
		reg14 = 0x09u;
	} else if (symbol_rate_msps > 1000u) {
		afe = afe_1p5g;
		afe_len = sizeof(afe_1p5g) / sizeof(afe_1p5g[0]);
		reg14 = 0x09u;
	} else if (symbol_rate_msps > 850u) {
		afe = afe_1p0g;
		afe_len = sizeof(afe_1p0g) / sizeof(afe_1p0g[0]);
		reg14 = 0x09u;
	} else if (symbol_rate_msps > 700u) {
		afe = afe_800;
		afe_len = sizeof(afe_800) / sizeof(afe_800[0]);
		reg14 = 0x09u;
	}
	if (symbol_rate_msps > 700u && cphy_hl != 0u) {
		say("CSIPHY: %u Msps high-loss equalization active (waffle_cam_cphy_hl=1)\n", symbol_rate_msps);
	}
	for (unsigned n = 0; n < 3; ++n) {
		uint32_t off = 0x200u + n * 0x400u;
		for (unsigned reg = 0xf4; reg <= 0xfc; reg += 4) {
			wcam_wr(base, off + reg, 0);
		}
		wcam_wr(base, off + 0xf0, 0xef);
		delay_for_interval(211, NSEC_PER_USEC);
	}
	for (unsigned n = 0; n < 3; ++n) {
		for (unsigned j = 0; j < sizeof(common)/sizeof(common[0]); ++j) {
			wcam_wr(base, 0x200u + n * 0x400u + common[j].offset, common[j].value);
		}
	}
	for (unsigned n = 0; n < 3; ++n) {
		for (unsigned j = 0; j < afe_len; ++j) {
			uint32_t val = afe[j].value;
			if (symbol_rate_msps > 700u && cphy_hl != 0u) {
				if (afe[j].offset == 0x6cu) {
					val = 0x07u;
				} else if (afe[j].offset == 0x8cu) {
					val = 0xf0u;
				}
			}
			wcam_wr(base, 0x200u + n * 0x400u + afe[j].offset, val);
		}
	}
	delay_for_interval(10, NSEC_PER_USEC);
	for (unsigned n = 0; n < 3; ++n) {
		uint32_t off = 0x200u + n * 0x400u;
		wcam_wr(base, off + 12u, settle & 255u);
		wcam_wr(base, off + 8u, settle >> 8);
		wcam_wr(base, off + 16u, 0);
		wcam_wr(base, off + 20u, reg14);
	}
}

static inline bool
wcam_tab_is_cphy(const struct wcam_tab *t)
{
	return t != NULL && t->lanes == 3u;
}

static inline uint32_t
wcam_tab_cphy_msps(const struct wcam_tab *t)
{
	if (t == NULL || t->lanes == 0u || t->output_pixel_clock == 0u) {
		return 0u;
	}
	uint64_t sym_hz = ((uint64_t)t->output_pixel_clock * 10ULL * 7ULL) / (16ULL * t->lanes);
	return (uint32_t)((sym_hz + 500000ULL) / 1000000ULL);
}

static bool
wcam_phy_up(vm_offset_t phy_base, uint8_t phy_idx, uint32_t settle_cnt, bool cphy, uint32_t symbol_rate_msps)
{
	if (wcam_phy_on) {
		return true;
	}
	if (phy_base == 0) {
		say("CSIPHY%u MMIO not mapped\n", phy_idx);
		return false;
	}
	bool cphy_rate_ok = (symbol_rate_msps >= 200u && symbol_rate_msps <= 2550u);
	if (cphy && !cphy_rate_ok) {
		say("CSIPHY%u unsupported C-PHY symbol rate %u Msps\n", phy_idx, symbol_rate_msps);
		return false;
	}
	/* CSIPHY supplies from live-dts.txt: csi-vdd-1p2 = ldoi3 (1.2 V), csi-vdd-0p9 = ldoi2 (0.88 V) */
	if (!annibale_rpmh_regulator("ldoi3", 1200u, true, ANNIBALE_RPMH_MODE_HPM) ||
	    !annibale_rpmh_regulator("ldoi2", 880u, true, ANNIBALE_RPMH_MODE_HPM)) {
		say("CSIPHY%u regulator vote (ldoi3/ldoi2) failed\n", phy_idx);
		return false;
	}
	wcam_phy_supplies_on = true;
	delay_for_interval(100, NSEC_PER_USEC);

	/* Enter reset -> lane enable (0x2a = 3 C-PHY trios, 0xd5 = 4 D-PHY lanes + clk) -> common regs */
	wcam_wr(phy_base, 0x1014u, 0u);
	wcam_wr(phy_base, 0x1000u, 1u);
	delay_for_interval(10, NSEC_PER_USEC);
	uint32_t lanes = cphy ? 0x2au : 0xd5u;
	uint32_t release = cphy ? 0x0eu : 0x02u;
	wcam_wr(phy_base, 0x1014u, lanes);
	wcam_wr(phy_base, 0x1084u, 0x00u);
	wcam_wr(phy_base, 0x108cu, 0x00u);
	delay_for_interval(5, NSEC_PER_USEC);
	wcam_wr(phy_base, 0x101cu, 0x7au);
	wcam_wr(phy_base, 0x1018u, 0x01u);

	uint32_t sc = settle_cnt & 0xffu;
	if (cphy) {
		wcam_cphy_program(phy_base, sc, symbol_rate_msps);
	} else for (size_t i = 0; i < sizeof(wcam_csiphy_2_2_0_2ph) / sizeof(wcam_csiphy_2_2_0_2ph[0]); i++) {
		const struct wcam_phy_reg *r = &wcam_csiphy_2_2_0_2ph[i];
		uint32_t v = r->param == 4u ? sc : (r->param == 64u ? 0u : r->val);
		wcam_wr(phy_base, r->off, v);
		if (r->delay_us != 0u) {
			delay_for_interval(r->delay_us, NSEC_PER_USEC);
		}
	}

	/* CSIPHY v2.2.0 IRQ enable table (csiphy_irq_reg_2_2_0) */
	wcam_wr(phy_base, 0x102cu, 0xffu);
	wcam_wr(phy_base, 0x1030u, 0xffu);
	wcam_wr(phy_base, 0x1034u, 0xfbu);
	wcam_wr(phy_base, 0x1038u, 0xffu);
	wcam_wr(phy_base, 0x103cu, 0x7fu);
	wcam_wr(phy_base, 0x1040u, 0xffu);
	wcam_wr(phy_base, 0x1044u, 0xffu);
	wcam_wr(phy_base, 0x1048u, 0xefu);
	wcam_wr(phy_base, 0x104cu, 0xffu);
	wcam_wr(phy_base, 0x1050u, 0xffu);
	wcam_wr(phy_base, 0x1054u, 0xffu);
	delay_for_interval(100, NSEC_PER_USEC);

	wcam_wr(phy_base, 0x1000u, release);
	if (cphy) {
		delay_for_interval(3048, NSEC_PER_USEC);
	}
	uint32_t lane_rb = wcam_rd(phy_base, 0x1014u);
	uint32_t rst_rb = wcam_rd(phy_base, 0x1000u);
	wcam_phy_on = (lane_rb == lanes && rst_rb == release);
	say("CSIPHY%u v2.2.0 %s (%s%s%u Msps): lane_en=%#x ctrl=%#x settle=%u\n",
	    phy_idx, wcam_phy_on ? "ready" : "FAILED", cphy ? "C-PHY" : "D-PHY",
	    cphy ? " " : " ", symbol_rate_msps, lane_rb, rst_rb, sc);
	return wcam_phy_on;
}

static bool
wcam_phy4_up(uint32_t settle_cnt)
{
	return wcam_phy_up(wcam_phy4, 4u, settle_cnt, false, 0u);
}

static void
wcam_phy_down(vm_offset_t phy_base)
{
	if (phy_base != 0 && (wcam_phy_on || wcam_phy_supplies_on)) {
		wcam_wr(phy_base, 0x1014u, 0u);
		wcam_wr(phy_base, 0x1000u, 1u);
		delay_for_interval(5, NSEC_PER_USEC);
	}
	wcam_phy_on = false;
	if (wcam_phy_supplies_on) {
		(void)annibale_rpmh_regulator("ldoi2", 880u, false, ANNIBALE_RPMH_MODE_NONE);
		(void)annibale_rpmh_regulator("ldoi3", 1200u, false, ANNIBALE_RPMH_MODE_NONE);
		wcam_phy_supplies_on = false;
	}
}

static void
wcam_phy4_down(void)
{
	wcam_phy_down(wcam_phy4);
}

/* ---- SM8650 CSID-lite880 + VFE-lite880 RDI0/WM0 (0x1400) -------------------------------------------- */

static bool
wcam_csid_idle(void)
{
	static const uint32_t paths[] = { 0x300u, 0x500u, 0x600u, 0x700u, 0x800u };
	static const uint32_t writers[] = { 0x1400u, 0x1500u, 0x1600u, 0x1700u, 0x1800u, 0x1900u };
	for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		uint32_t v = wcam_rd(wcam_csid, paths[i]);
		if (v == UINT32_MAX || (v & (1u << 31)) != 0u) {
			return false;
		}
	}
	for (size_t i = 0; i < sizeof(writers) / sizeof(writers[0]); i++) {
		uint32_t v = wcam_rd(wcam_csid, writers[i]);
		if (v == UINT32_MAX || (v & 1u) != 0u || wcam_rd(wcam_csid, writers[i] + 0x80u) != 0u) {
			return false;
		}
	}
	return true;
}

static bool
wcam_csid_reset(bool global)
{
	if (wcam_reset_failed) {
		return false;
	}
	wcam_wr(wcam_csid, WCAM_CSID_TOP_CLEAR, 1u);
	wcam_wr(wcam_csid, WCAM_CSID_IRQ_CMD, 1u);
	if (!wcam_poll(wcam_csid, WCAM_CSID_TOP_STATUS, 1u, 0u, 5000u)) {
		return false;
	}
	wcam_wr(wcam_csid, WCAM_CSID_TOP_MASK, 1u);
	if (global) {
		wcam_wr(wcam_csid, WCAM_CSID_RX_CFG0, 0u);
		wcam_wr(wcam_csid, WCAM_CSID_RX_CFG1, 0u);
	}
	wcam_wr(wcam_csid, WCAM_CSID_RESET_CFG, global ? 0x11u : 1u);
	wcam_wr(wcam_csid, WCAM_CSID_RESET_CMD, global ? 2u : 1u);
	bool done = wcam_poll(wcam_csid, WCAM_CSID_TOP_STATUS, 1u, 1u, 100000u);
	uint32_t top = wcam_rd(wcam_csid, WCAM_CSID_TOP_STATUS);
	done = done && top != UINT32_MAX && (top & 1u) != 0u;
	if (done) {
		wcam_wr(wcam_csid, WCAM_CSID_TOP_CLEAR, 1u);
		wcam_wr(wcam_csid, WCAM_CSID_IRQ_CMD, 1u);
	} else {
		wcam_reset_failed = true;
		say("CSID-lite0 reset timeout (global=%u top=%#x)\n", global ? 1u : 0u, top);
	}
	return done;
}

static bool
wcam_csid_configure_phy(const struct wcam_tab *t, uint64_t first_pa, uint32_t phy_sel)
{
	wcam_cached_csid_ver = wcam_rd(wcam_csid, WCAM_CSID_HW_VERSION);
	wcam_cached_vfe_ver = wcam_rd(wcam_csid, WCAM_VFE_HW_VERSION);
	uint32_t bus_ver = wcam_rd(wcam_csid, WCAM_VFE_BUS_HW_VERSION);
	say("CSID-lite0 ver=%#x VFE-lite0 ver=%#x bus_ver=%#x phy_sel=%u\n",
	    wcam_cached_csid_ver, wcam_cached_vfe_ver, bus_ver, phy_sel);
	if (wcam_cached_csid_ver == 0u || wcam_cached_csid_ver == UINT32_MAX ||
	    wcam_cached_vfe_ver == 0u || wcam_cached_vfe_ver == UINT32_MAX) {
		return false;
	}
	if (!wcam_csid_idle()) {
		say("CSID/VFE-lite0 not idle before configure\n");
		return false;
	}
	wcam_path_configured = true;
	if (!wcam_csid_reset(true)) {
		return false;
	}
	wcam_wr(wcam_csid, WCAM_CSID_TOP_CLEAR, UINT32_MAX);
	wcam_wr(wcam_csid, WCAM_CSID_BUF_CLEAR, UINT32_MAX);
	wcam_wr(wcam_csid, WCAM_CSID_RX_CLEAR, UINT32_MAX);
	wcam_wr(wcam_csid, WCAM_CSID_PATH_CLEAR, UINT32_MAX);
	wcam_wr(wcam_csid, WCAM_CSID_IRQ_CMD, 1u);
	if (!wcam_poll(wcam_csid, WCAM_CSID_BUF_STATUS, WCAM_RDI0_DONE, 0u, 5000u)) {
		return false;
	}
	wcam_wr(wcam_csid, WCAM_CSID_BUF_MASK, WCAM_RDI0_DONE);
	wcam_wr(wcam_csid, WCAM_CSID_RX_MASK, WCAM_RX_FATAL);
	wcam_wr(wcam_csid, WCAM_CSID_PATH_MASK, WCAM_PATH_FATAL | 0x18u);
	wcam_wr(wcam_csid, WCAM_CSID_TOP_MASK, 1u | 0x2000u | 0x100u | 0x10u);
	wcam_wr(wcam_csid, WCAM_VFE_BUS_IRQ_MASK, 0u);
	wcam_wr(wcam_csid, WCAM_VFE_BUS_IRQ_CLEAR, UINT32_MAX);
	wcam_wr(wcam_csid, WCAM_VFE_BUS_IRQ_CMD, 1u);

	/* RX_CFG0: lanes (lanes-1), lane_assign=0x3210, phy_sel=(csiphy_idx + 1), C-PHY for CSIPHY0/1/2 3-trio */
	uint32_t lanes = (t->lanes >= 1u && t->lanes <= 4u) ? t->lanes : 4u;
	uint32_t rx0 = (lanes - 1u) | (0x3210u << 4) | ((phy_sel & 0xfu) << 20);
	if ((phy_sel == 1u || phy_sel == 2u || phy_sel == 3u) && lanes == 3u) {
		rx0 |= 1u << 24;  /* CSIPHY0/1/2 C-PHY (OV64B40 / LYT-808 / IMX581) */
	}
	wcam_wr(wcam_csid, WCAM_CSID_RX_CFG0, rx0);
	wcam_wr(wcam_csid, WCAM_CSID_RX_CFG1, (1u << 6) | 1u);

	/* RDI0 path: VC=0, DT=0x2b (RAW10), decode=2 (MIPI RAW10), packing=1, timestamp strobe=2 */
	uint32_t dt = t->data_type != 0u ? (t->data_type & 0x3fu) : 0x2bu;
	uint32_t path0 = (dt << 16) | (2u << 12) | (2u << 8) | (1u << 6);
	wcam_wr(wcam_csid, WCAM_CSID_PATH_CFG0, path0);
	wcam_wr(wcam_csid, WCAM_CSID_PATH_CTRL, 0u);
	wcam_wr(wcam_csid, WCAM_CSID_PATH_MULTI_VCDT, 0u);
	wcam_wr(wcam_csid, WCAM_CSID_PATH_CFG1, 1u << 15);
	wcam_wr(wcam_csid, WCAM_CSID_PATH_ERR_REC0, 9u);
	wcam_wr(wcam_csid, WCAM_CSID_PATH_IRQ_SUB_PAT, 1u);
	wcam_wr(wcam_csid, WCAM_CSID_PATH_IRQ_SUB_PER, 0u);
	wcam_wr(wcam_csid, WCAM_CSID_PATH_PIX_DROP_PAT, 0u);
	wcam_wr(wcam_csid, WCAM_CSID_PATH_PIX_DROP_PER, 0u);
	wcam_wr(wcam_csid, WCAM_CSID_PATH_LINE_DROP_PAT, 0u);
	wcam_wr(wcam_csid, WCAM_CSID_PATH_LINE_DROP_PER, 0u);
	wcam_wr(wcam_csid, WCAM_CSID_PATH_CFG0, path0 | (1u << 31));

	/* VFE-lite880 WM0 @ 0x1400: line-based RAW10, width in 16-byte units, stride in bytes */
	uint32_t wm_img0 = (t->height << 16) | (wcam_stride / 16u);
	wcam_wr(wcam_csid, WCAM_WM0_CFG, 0u);
	wcam_wr(wcam_csid, WCAM_WM0_IMAGE_CFG0, wm_img0);
	wcam_wr(wcam_csid, WCAM_WM0_IMAGE_CFG1, 0u);
	wcam_wr(wcam_csid, WCAM_WM0_IMAGE_CFG2, wcam_stride);
	wcam_wr(wcam_csid, WCAM_WM0_PACKER, 0u);            /* PACKER_FMT_VER3_PLAIN_128 */
	wcam_wr(wcam_csid, WCAM_WM0_FRAME_INCR, wcam_dma_bytes >> 8);
	wcam_wr(wcam_csid, WCAM_WM0_HEADER, 0u);
	wcam_wr(wcam_csid, WCAM_WM0_LINE_DONE, 0u);
	wcam_wr(wcam_csid, WCAM_WM0_IRQ_PERIOD, 0u);
	wcam_wr(wcam_csid, WCAM_WM0_IRQ_PATTERN, 1u);
	wcam_wr(wcam_csid, WCAM_WM0_PREFETCH, 0u);
	wcam_wr(wcam_csid, WCAM_WM0_PREFETCH_MAX, 0u);
	wcam_wr(wcam_csid, WCAM_WM0_ADDR_CFG, (uint32_t)(first_pa & 0xffu));
	wcam_wr(wcam_csid, WCAM_WM0_DBG_CFG, 0x101u);

	wcam_wr(wcam_csid, WCAM_VFE_BUS_OVF_CLEAR, UINT32_MAX);
	wcam_overflow_stale = wcam_rd(wcam_csid, WCAM_VFE_BUS_OVERFLOW);

	return wcam_rd(wcam_csid, WCAM_CSID_PATH_CFG0) == (path0 | (1u << 31)) &&
	       wcam_rd(wcam_csid, WCAM_WM0_IMAGE_CFG0) == wm_img0 &&
	       wcam_rd(wcam_csid, WCAM_WM0_IMAGE_CFG2) == wcam_stride;
}

static bool
wcam_csid_configure(const struct wcam_tab *t, uint64_t first_pa)
{
	return wcam_csid_configure_phy(t, first_pa, 5u);
}

/* ---- SM8650 CSID-lite880 RDI1 (VC=0 DT=0x30) + VFE-lite880 WM1 (0x1500) LYT-808 QPD/PDAF ------------ */

static bool
wcam_pd_enabled(void)
{
	if (!wcam_boot_pdaf_parsed) {
		wcam_boot_pdaf_parsed = true;
		(void)PE_parse_boot_argn("waffle_cam_pdaf", &wcam_boot_pdaf, sizeof(wcam_boot_pdaf));
	}
	return wcam_boot_pdaf != 0u;
}

static bool
wcam_pd_geometry(const struct wcam_tab *t, uint32_t *w_out, uint32_t *h_out,
    uint32_t *stride_out, uint32_t *bytes_out, uint32_t *dma_out)
{
	if (!wcam_pd_enabled() || t == NULL || t->slave != 0x1au || t->id != 0x9186u || t->lanes != 3u) {
		return false;
	}
	uint32_t pw = 0u, ph = 0u;
	if ((t->mode == 21u || t->mode == 2u) && t->width == 4096u && t->height == 3072u) {
		pw = 4096u;
		ph = 768u;
	} else if ((t->mode == 3u || t->mode == 4u || t->mode == 26u) && t->width == 4096u && t->height == 2304u) {
		pw = 4096u;
		ph = 576u;
	} else {
		return false;
	}
	uint32_t ps = wcam_raw10_stride(pw);
	uint32_t pb = ps * ph;
	uint32_t pdma = (pb + 511u) & ~511u;
	if (pdma == 0u || pdma > WCAM_PD_SLOT_SIZE) {
		return false;
	}
	if (w_out != NULL) *w_out = pw;
	if (h_out != NULL) *h_out = ph;
	if (stride_out != NULL) *stride_out = ps;
	if (bytes_out != NULL) *bytes_out = pb;
	if (dma_out != NULL) *dma_out = pdma;
	return true;
}

/*
 * Configure RDI1 (0x0600, VC=0 DT=0x30) + WM1 (0x1500) alongside RDI0/WM0.
 * Strictly non-fatal: if disabled, unsupported, or DMA alloc/verify fails, RDI0 continues unaffected.
 */
static void
wcam_pd_configure(const struct wcam_tab *t, uint32_t slots)
{
	wcam_pd_configured = false;
	wcam_pd_diag_count = 0u;
	wcam_pd_frame_flags = 0u;
	wcam_pd_ready_flags = 0u;
	wcam_pd_width = wcam_pd_height = wcam_pd_stride = wcam_pd_bytes = wcam_pd_dma_bytes = 0u;

	uint32_t pw = 0u, ph = 0u, ps = 0u, pb = 0u, pdma = 0u;
	if (!wcam_pd_geometry(t, &pw, &ph, &ps, &pb, &pdma) || !wcam_pd_buf_alloc(slots)) {
		return;
	}
	for (uint32_t s = 0u; s < slots; s++) {
		vm_offset_t va = wcam_pd_vbase + (vm_offset_t)s * WCAM_PD_SLOT_SIZE;
		bzero((void *)va, pdma);
		FlushPoC_DcacheRegion(va, pdma);
	}

	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_CLEAR, UINT32_MAX);
	wcam_wr(wcam_csid, WCAM_CSID_IRQ_CMD, 1u);
	/* Keep RDI0_DONE + RDI1_DONE unmasked and enable RDI1 top IRQ (0x200); RDI0_DONE remains the frame fence. */
	wcam_wr(wcam_csid, WCAM_CSID_BUF_MASK, WCAM_RDI0_DONE | WCAM_RDI1_DONE);
	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_MASK, WCAM_PATH_FATAL | 0x18u);
	wcam_wr(wcam_csid, WCAM_CSID_TOP_MASK, 1u | 0x2000u | 0x200u | 0x100u | 0x10u);

	/* LYT-808 QPD secondary stream: CID/dt_id=1 (distinct from RDI0 CID=0), VC=0, DT=0x30, decode=2 (MIPI RAW10). */
	uint32_t path1 = (1u << 27) | (0u << 22) | (0x30u << 16) | (2u << 12) | (2u << 8) | (1u << 6);
	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_CFG0, path1);
	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_CTRL, 0u);
	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_MULTI_VCDT, 0u);
	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_CFG1, (1u << 15) | (1u << 3));
	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_ERR_REC0, 9u);
	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_IRQ_SUB_PAT, 1u);
	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_IRQ_SUB_PER, 0u);
	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_PIX_DROP_PAT, 0u);
	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_PIX_DROP_PER, 0u);
	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_LINE_DROP_PAT, 0u);
	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_LINE_DROP_PER, 0u);
	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_CFG0, path1 | (1u << 31));

	/* VFE-lite880 WM1 @ 0x1500 in FRAME_BASED_MODE (width/stride = 0xFFFF, CFG bit 16)
	 * per Qualcomm cam_vfe_bus_ver3.c so LYT-808 QPD DT=0x30 never trips WM1 OOB image_size_violation;
	 * leave WM1_SYS_CACHE (0x1568) at its reset value. */
	uint32_t wm1_img0 = 0x0000ffffu;
	uint32_t wm1_img2 = 0x0000ffffu;
	wcam_wr(wcam_csid, WCAM_WM1_CFG, 0u);
	wcam_wr(wcam_csid, WCAM_WM1_IMAGE_CFG0, wm1_img0);
	wcam_wr(wcam_csid, WCAM_WM1_IMAGE_CFG1, 0u);
	wcam_wr(wcam_csid, WCAM_WM1_IMAGE_CFG2, wm1_img2);
	wcam_wr(wcam_csid, WCAM_WM1_PACKER, 0u);
	wcam_wr(wcam_csid, WCAM_WM1_FRAME_INCR, pdma >> 8);
	wcam_wr(wcam_csid, WCAM_WM1_HEADER, 0u);
	wcam_wr(wcam_csid, WCAM_WM1_LINE_DONE, 0u);
	wcam_wr(wcam_csid, WCAM_WM1_IRQ_PERIOD, 0u);
	wcam_wr(wcam_csid, WCAM_WM1_IRQ_PATTERN, 1u);
	wcam_wr(wcam_csid, WCAM_WM1_PREFETCH, 1u);
	wcam_wr(wcam_csid, WCAM_WM1_PREFETCH_MAX, 0xffffffffu);
	wcam_wr(wcam_csid, WCAM_WM1_ADDR_CFG, (uint32_t)(wcam_pd_pbase[0] & 0xffu));
	wcam_wr(wcam_csid, WCAM_WM1_DBG_CFG, 0x101u);

	if (wcam_rd(wcam_csid, WCAM_CSID_RDI1_PATH_CFG0) != (path1 | (1u << 31)) ||
	    wcam_rd(wcam_csid, WCAM_WM1_IMAGE_CFG0) != wm1_img0 ||
	    wcam_rd(wcam_csid, WCAM_WM1_IMAGE_CFG2) != wm1_img2) {
		wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_CFG0, 0u);
		wcam_wr(wcam_csid, WCAM_WM1_CFG, 0u);
		wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_MASK, 0u);
		wcam_wr(wcam_csid, WCAM_CSID_BUF_MASK, WCAM_RDI0_DONE);
		say("pdaf: RDI1/WM1 configure readback mismatch (disabled, non-fatal)\n");
		return;
	}
	wcam_pd_width = pw;
	wcam_pd_height = ph;
	wcam_pd_stride = ps;
	wcam_pd_bytes = pb;
	wcam_pd_dma_bytes = pdma;
	wcam_pd_configured = true;
}

static void
wcam_pd_arm_first(void)
{
	if (!wcam_pd_configured) {
		return;
	}
	wcam_wr(wcam_csid, WCAM_WM1_ADDR, (uint32_t)(wcam_pd_pbase[0] >> 8));
	wcam_wr(wcam_csid, WCAM_WM1_ADDR_CFG, (uint32_t)(wcam_pd_pbase[0] & 0xffu));
	wcam_wr(wcam_csid, WCAM_WM1_CFG, WCAM_WM_CFG_FRAME_BASED | 1u);
}

static void
wcam_pd_resume(void)
{
	if (!wcam_pd_configured) {
		return;
	}
	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_CTRL, 1u);
}

static inline uint32_t
wcam_pd_rup_aup(void)
{
	return WCAM_RUP_AUP_RDI0 | (wcam_pd_configured ? WCAM_RUP_AUP_RDI1 : 0u);
}

static inline uint32_t
wcam_pd_buf_clear_mask(void)
{
	return WCAM_RDI0_DONE | (wcam_pd_configured ? WCAM_RDI1_DONE : 0u);
}

static void
wcam_pd_check_done(uint32_t buf_status, uint32_t top_status, uint32_t slot)
{
	wcam_pd_frame_flags = 0u;
	if (!wcam_pd_configured || slot >= wcam_pd_slots) {
		return;
	}
	uint32_t wm1_cons = wcam_rd(wcam_csid, WCAM_WM1_CONSUMED);
	uint32_t wm1_last = wcam_rd(wcam_csid, WCAM_WM1_LAST_ADDR);
	uint32_t wm1_fifo = wcam_rd(wcam_csid, WCAM_WM1_FIFO);
	uint32_t rdi1_path = wcam_rd(wcam_csid, WCAM_CSID_RDI1_PATH_STATUS);
	uint32_t ovf = wcam_rd(wcam_csid, WCAM_VFE_BUS_OVERFLOW);
	uint32_t expected = (uint32_t)(wcam_pd_pbase[slot] >> 8);
	bool overflowed = ovf != UINT32_MAX && (ovf & ~wcam_overflow_stale) != 0u;
	bool rdi1_done = (buf_status & WCAM_RDI1_DONE) != 0u;
	if (rdi1_done && !overflowed && wm1_cons == expected) {
		wcam_pd_frame_flags |= ANNIBALE_CAM_PD_VALID;
	} else if (overflowed) {
		wcam_pd_frame_flags |= ANNIBALE_CAM_PD_OVERFLOW;
	}
	if (wcam_pd_diag_count < 4u) {
		uint32_t oob = wcam_rd(wcam_csid, WCAM_VFE_BUS_OOB);
		uint32_t viol = wcam_rd(wcam_csid, WCAM_VFE_BUS_VIOLATION);
		uint32_t dbg0 = wcam_rd(wcam_csid, WCAM_WM1_DBG0);
		uint32_t dbg1 = wcam_rd(wcam_csid, WCAM_WM1_DBG1);
		uint32_t fmtm = wcam_rd(wcam_csid, WCAM_CSID_RDI1_FMT_MEASURE0);
		say("pdaf: frame%u buf=%#x top=%#x rdi1_path=%#x wm1_cons=%#x last=%#x exp=%#x "
		    "fifo=%#x ovf=%#x oob=%#x viol=%#x dbg=%#x/%#x fmt=%ux%u valid=%u\n",
		    wcam_pd_diag_count, buf_status, top_status, rdi1_path, wm1_cons, wm1_last,
		    expected, wm1_fifo, ovf, oob, viol, dbg0, dbg1,
		    fmtm & 0xffffu, (fmtm >> 16) & 0xffffu,
		    (wcam_pd_frame_flags & ANNIBALE_CAM_PD_VALID) != 0u ? 1u : 0u);
		wcam_pd_diag_count++;
	}
}

static void
wcam_pd_queue_next(uint32_t next_slot)
{
	if (!wcam_pd_configured || next_slot >= wcam_pd_slots) {
		return;
	}
	wcam_wr(wcam_csid, WCAM_WM1_ADDR, (uint32_t)(wcam_pd_pbase[next_slot] >> 8));
	wcam_wr(wcam_csid, WCAM_WM1_ADDR_CFG, (uint32_t)(wcam_pd_pbase[next_slot] & 0xffu));
	wcam_wr(wcam_csid, WCAM_WM1_CFG, WCAM_WM_CFG_FRAME_BASED | 1u);
}

static void
wcam_pd_finish_slot(uint32_t finished_slot)
{
	wcam_pd_ready_flags = wcam_pd_frame_flags;
	if (wcam_pd_configured && finished_slot < wcam_pd_slots && wcam_pd_vbase != 0) {
		FlushPoC_DcacheRegion(wcam_pd_vbase + (vm_offset_t)finished_slot * WCAM_PD_SLOT_SIZE,
		    wcam_pd_dma_bytes);
	}
}

static bool
wcam_pd_stop_and_drain(bool spin)
{
	if (!wcam_pd_configured) {
		return true;
	}
	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_CFG0, 0u);
	wcam_wr(wcam_csid, WCAM_WM1_CFG, 0u);
	bool drained = spin ?
	    wcam_spin_poll(wcam_csid, WCAM_WM1_FIFO, UINT32_MAX, 0u, 50000u) :
	    wcam_poll(wcam_csid, WCAM_WM1_FIFO, UINT32_MAX, 0u, 100000u);
	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_MASK, 0u);
	wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_CLEAR, UINT32_MAX);
	wcam_pd_configured = false;
	wcam_pd_frame_flags = 0u;
	return drained && wcam_rd(wcam_csid, WCAM_CSID_RDI1_PATH_CFG0) == 0u &&
	    wcam_rd(wcam_csid, WCAM_WM1_CFG) == 0u;
}

/* ---- Integer-only MIPI RAW10 pixel statistics (ZERO floating point!) -------------------------------- */

struct wcam_frame_stats {
	uint32_t samples;
	uint32_t nonzero;
	uint32_t nonzero_permille;      /* 0..1000 */
	uint32_t min_px;
	uint32_t max_px;
	uint32_t mean_px;               /* 0..1023 */
	uint32_t row_var_mean;          /* mean per-row variance across sampled rows */
	uint32_t distinct_luma;         /* distinct 8-bit MSB values seen (0..256) */
};

static void
wcam_compute_raw10_stats(const uint8_t *buf, uint32_t width, uint32_t height,
    uint32_t stride, struct wcam_frame_stats *out)
{
	bzero(out, sizeof(*out));
	if (buf == NULL || width < 4u || height == 0u || stride < (width * 5u) / 4u) {
		return;
	}
	uint32_t seen[8] = { 0 };       /* 256-bit bitmap of observed 8-bit MSBs */
	uint64_t total_sum = 0;
	uint64_t row_var_sum = 0;
	uint32_t row_count = 0;
	uint32_t min_v = 1023u, max_v = 0u;
	uint32_t nonzero = 0u, samples = 0u;
	uint32_t y_step = height > 32u ? (height / 32u) : 1u;
	uint32_t g_count = width / 4u;
	uint32_t g_step = g_count > 64u ? (g_count / 64u) : 1u;

	for (uint32_t y = 0; y < height; y += y_step) {
		const uint8_t *row = buf + (size_t)y * stride;
		uint64_t rsum = 0, rsum2 = 0;
		uint32_t rcnt = 0;
		for (uint32_t g = 0; g < g_count; g += g_step) {
			const uint8_t *p = row + g * 5u;
			uint8_t lsb = p[4];
			for (uint32_t k = 0; k < 4u; k++) {
				uint8_t msb = p[k];
				uint32_t px = ((uint32_t)msb << 2) | (((uint32_t)lsb >> (2u * k)) & 3u);
				if (px != 0u) {
					nonzero++;
				}
				if (px < min_v) {
					min_v = px;
				}
				if (px > max_v) {
					max_v = px;
				}
				seen[msb >> 5] |= (1u << (msb & 31u));
				rsum += px;
				rsum2 += (uint64_t)px * (uint64_t)px;
				rcnt++;
			}
		}
		if (rcnt > 0u) {
			uint64_t rmean = rsum / rcnt;
			uint64_t rmean2 = rsum2 / rcnt;
			uint64_t rvar = rmean2 > rmean * rmean ? (rmean2 - rmean * rmean) : 0u;
			row_var_sum += rvar;
			row_count++;
			total_sum += rsum;
			samples += rcnt;
		}
	}
	uint32_t distinct = 0;
	for (uint32_t i = 0; i < 8u; i++) {
		uint32_t w = seen[i];
		while (w != 0u) {
			distinct += (w & 1u);
			w >>= 1;
		}
	}
	out->samples = samples;
	out->nonzero = nonzero;
	out->nonzero_permille = samples != 0u ? (uint32_t)(((uint64_t)nonzero * 1000ULL) / samples) : 0u;
	out->min_px = samples != 0u ? min_v : 0u;
	out->max_px = max_v;
	out->mean_px = samples != 0u ? (uint32_t)(total_sum / samples) : 0u;
	out->row_var_mean = row_count != 0u ? (uint32_t)(row_var_sum / row_count) : 0u;
	out->distinct_luma = distinct;
}

/* ---- Sony IMX615 exposure & analog gain (verified from com.qti.sensor.imx615.so) -------------------- */

/*
 * com.qti.sensor.imx615.so uses:
 *   - 0x0104 (1B): group_param_hold (1=hold, 0=release)
 *   - 0x0340/0x0341 (2B BE): frame_length_lines (FLL, min 2512)
 *   - 0x0202/0x0203 (2B BE): coarse_integration_time (CIT, [4 .. FLL - 18])
 *   - 0x0204/0x0205 (2B BE): ana_gain_global = 1024 - floor(1024 * 256 / gain_q8), clamped [0 .. 1008]
 *     (gain_q8=256 -> 1x -> reg 0; gain_q8=512 -> 2x -> reg 512; gain_q8=16384 -> 64x -> reg 1008)
 */
static uint16_t
wcam_imx615_gain_reg(uint32_t gain_q8)
{
	if (gain_q8 <= WCAM_IMX615_GAIN_UNITY) {
		return 0u;
	}
	if (gain_q8 >= WCAM_IMX615_GAIN_MAX) {
		return 1008u;
	}
	uint32_t div = (1024u * WCAM_IMX615_GAIN_UNITY) / gain_q8;
	uint32_t reg = div >= 1024u ? 0u : (1024u - div);
	return (uint16_t)(reg > 1008u ? 1008u : reg);
}

/*
 * Sony LYT-808 (OnePlus 12 /odm/lib64/camera/com.qti.sensor.lyt808.so):
 *   14-bit analog gain: reg = 16384 - floor(16384 * 256 / gain_q8), clamped [0 .. 0x3f00] (64x).
 *   0x0204 = (reg >> 8) & 0x3f, 0x0205 = reg & 0xff.
 */
static uint16_t
wcam_lyt808_gain_reg(uint32_t gain_q8)
{
	if (gain_q8 <= WCAM_IMX615_GAIN_UNITY) {
		return 0u;
	}
	if (gain_q8 >= WCAM_IMX615_GAIN_MAX) {
		return 0x3f00u;
	}
	uint32_t div = (16384u * WCAM_IMX615_GAIN_UNITY) / gain_q8;
	uint32_t reg = div >= 16384u ? 0u : (16384u - div);
	return (uint16_t)(reg > 0x3f00u ? 0x3f00u : reg);
}

/*
 * Sony IMX581 rear-uw (OnePlus 12 /odm/lib64/camera/com.qti.sensor.imx581.so, mode 1):
 *   10-bit analog gain: reg = 1024 - floor(1024 * 256 / gain_q8), clamped [0 .. 0x3c0] (16x max).
 *   0x0204 = (reg >> 8) & 0x03, 0x0205 = reg & 0xff.
 */
#define WCAM_IMX581_GAIN_MAX            4096u   /* 16.0x in Q8 */
#define WCAM_IMX581_MARGIN              48u
static uint16_t
wcam_imx581_gain_reg(uint32_t gain_q8)
{
	if (gain_q8 <= WCAM_IMX615_GAIN_UNITY) {
		return 0u;
	}
	if (gain_q8 >= WCAM_IMX581_GAIN_MAX) {
		return 0x03c0u;
	}
	uint32_t div = (1024u * WCAM_IMX615_GAIN_UNITY) / gain_q8;
	uint32_t reg = div >= 1024u ? 0u : (1024u - div);
	return (uint16_t)(reg > 0x03c0u ? 0x03c0u : reg);
}

/*
 * OmniVision OV64B40 rear-tele (OnePlus 12 /odm/lib64/camera/com.qti.sensor.ov64b40_tele.so, mode 21):
 *   Linear Q8 analog gain: reg = gain_q8 clamped [0x0100 .. 0x0fff] (1x .. 15.996x).
 *   0x3508 = (reg >> 8) & 0x0f, 0x3509 = reg & 0xff.
 */
#define WCAM_OV64B40_GAIN_MAX           4095u   /* 15.996x in Q8 */
#define WCAM_OV64B40_MARGIN             34u
static uint16_t
wcam_ov64b40_gain_reg(uint32_t gain_q8)
{
	if (gain_q8 <= WCAM_IMX615_GAIN_UNITY) {
		return 0x0100u;
	}
	if (gain_q8 >= WCAM_OV64B40_GAIN_MAX) {
		return 0x0fffu;
	}
	return (uint16_t)gain_q8;
}

static bool
wcam_imx615_apply_exposure(uint8_t slave, uint32_t fll, uint32_t lines, uint32_t gain_q8)
{
	if (fll < WCAM_IMX615_FLL_MIN) {
		fll = WCAM_IMX615_FLL_MIN;
	} else if (fll > WCAM_IMX615_FLL_MAX) {
		fll = WCAM_IMX615_FLL_MAX;
	}
	uint32_t max_lines = fll - WCAM_IMX615_MARGIN;
	if (lines < 4u) {
		lines = 4u;
	} else if (lines > max_lines) {
		lines = max_lines;
	}
	uint16_t gain_reg = wcam_imx615_gain_reg(gain_q8);
	const struct {
		uint16_t reg;
		uint8_t val;
	} ops[] = {
		{ 0x0104u, 0x01u },
		{ 0x0340u, (uint8_t)((fll >> 8) & 0xffu) },
		{ 0x0341u, (uint8_t)(fll & 0xffu) },
		{ 0x0202u, (uint8_t)((lines >> 8) & 0xffu) },
		{ 0x0203u, (uint8_t)(lines & 0xffu) },
		{ 0x0204u, (uint8_t)((gain_reg >> 8) & 0x03u) },
		{ 0x0205u, (uint8_t)(gain_reg & 0xffu) },
		{ 0x0104u, 0x00u },
	};
	for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
		if (!sensor_write(slave, ops[i].reg, ops[i].val, 1u) &&
		    !sensor_write(slave, ops[i].reg, ops[i].val, 1u)) {
			say("IMX615 exposure write %#06x=%#x failed\n", ops[i].reg, ops[i].val);
			if (i != sizeof(ops) / sizeof(ops[0]) - 1u) {
				(void)sensor_write(slave, 0x0104u, 0u, 1u);
			}
			return false;
		}
	}
	return true;
}

/* ---- Frame wait & safe teardown for waffle_cam=5 and /dev/annibale-camera --------------------------- */

struct wcam_wait_result {
	int error;
	uint32_t buf_irq, top_irq, rx_irq, path_irq;
	uint32_t consumed_addr;
	uint32_t bus_ovf, bus_oob;
	uint64_t time;
};

static void
wcam_wait_frame(uint64_t expected_pa, struct wcam_wait_result *res)
{
	bzero(res, sizeof(*res));
	uint32_t expected_hi = (uint32_t)(expected_pa >> 8);
	/* 30 x 50ms slices = 1500ms total; check wcam_dev_abort per slice & poll so teardown aborts <=50ms. */
	for (uint32_t slice = 0; slice < 30u; slice++) {
		if (__atomic_load_n(&wcam_dev_abort, __ATOMIC_ACQUIRE)) {
			res->bus_ovf = wcam_rd(wcam_csid, WCAM_VFE_BUS_OVERFLOW);
			res->bus_oob = wcam_rd(wcam_csid, WCAM_VFE_BUS_OOB);
			res->error = EINTR;
			return;
		}
		for (uint32_t elapsed = 0; elapsed < 50000u; elapsed += 200u) {
			if (__atomic_load_n(&wcam_dev_abort, __ATOMIC_ACQUIRE)) {
				res->bus_ovf = wcam_rd(wcam_csid, WCAM_VFE_BUS_OVERFLOW);
				res->bus_oob = wcam_rd(wcam_csid, WCAM_VFE_BUS_OOB);
				res->error = EINTR;
				return;
			}
			uint32_t buf = wcam_rd(wcam_csid, WCAM_CSID_BUF_STATUS);
			uint32_t top = wcam_rd(wcam_csid, WCAM_CSID_TOP_STATUS);
			uint32_t rx = wcam_rd(wcam_csid, WCAM_CSID_RX_STATUS);
			uint32_t path = wcam_rd(wcam_csid, WCAM_CSID_PATH_STATUS);
			res->buf_irq |= buf;
			res->top_irq |= top;
			res->rx_irq |= rx;
			res->path_irq |= path;
			if (buf == UINT32_MAX || top == UINT32_MAX || rx == UINT32_MAX || path == UINT32_MAX) {
				res->error = EIO;
				return;
			}
			if ((res->buf_irq & WCAM_RDI0_DONE) != 0u) {
				res->consumed_addr = wcam_rd(wcam_csid, WCAM_WM0_CONSUMED);
				res->bus_ovf = wcam_rd(wcam_csid, WCAM_VFE_BUS_OVERFLOW);
				res->bus_oob = wcam_rd(wcam_csid, WCAM_VFE_BUS_OOB);
				res->time = mach_absolute_time();
				if (res->consumed_addr != expected_hi) {
					res->error = EIO;
				} else if ((res->rx_irq & WCAM_RX_FATAL) != 0u ||
				    (res->path_irq & WCAM_PATH_FATAL) != 0u) {
					res->error = EIO;
				} else {
					res->error = 0;
				}
				return;
			}
			uint32_t ovf = wcam_rd(wcam_csid, WCAM_VFE_BUS_OVERFLOW);
			uint32_t ovf_mask = ~wcam_overflow_stale;
			if (wcam_pd_configured) {
				/* WM1 (bit 1) overflow only invalidates PD; never stall/abort main RDI0 capture. */
				ovf_mask &= ~(1u << 1);
			}
			if (ovf != UINT32_MAX && (ovf & ovf_mask) != 0u) {
				res->bus_ovf = ovf;
				res->bus_oob = wcam_rd(wcam_csid, WCAM_VFE_BUS_OOB);
				res->error = ENOBUFS;
				return;
			}
			delay_for_interval(200, NSEC_PER_USEC);
		}
	}
	res->bus_ovf = wcam_rd(wcam_csid, WCAM_VFE_BUS_OVERFLOW);
	res->bus_oob = wcam_rd(wcam_csid, WCAM_VFE_BUS_OOB);
	res->error = ETIMEDOUT;
}

static bool
wcam_pipeline_stop(const struct wcam_tab *t, const struct wcam_reg *off_regs, bool check_fifo)
{
	bool ok = true;
	if (wcam_sensor_streaming) {
		bool stream_off_ok = (t != NULL && off_regs != NULL) &&
		    tab_write(t, off_regs, t->off_count, "stream off");
		wcam_sensor_streaming = false;
		if (!stream_off_ok) {
			/* Stream-off I2C NACK: force reset low + gate MCLK before CSID reset so MIPI
			 * lanes go idle and CSID reset completes cleanly (matching return_quiesce). */
			say("front stream-off NACK: forcing reset low + MCLK off before CSID reset\n");
			reset_line(false);
			mclk_off();
			ms(10);
		} else {
			ms(40);
		}
	}
	if (wcam_path_configured || wcam_submitted) {
		if (!wcam_csid_reset(true)) {
			ok = false;
		}
		wcam_wr(wcam_csid, WCAM_CSID_RX_CFG0, 0u);
		wcam_wr(wcam_csid, WCAM_CSID_RX_CFG1, 0u);
		wcam_wr(wcam_csid, WCAM_CSID_PATH_CFG0, 0u);
		wcam_wr(wcam_csid, WCAM_WM0_CFG, 0u);
		if (check_fifo && !wcam_poll(wcam_csid, WCAM_WM0_FIFO, UINT32_MAX, 0u, 100000u)) {
			say("WM0 FIFO did not drain (%#x)\n", wcam_rd(wcam_csid, WCAM_WM0_FIFO));
			ok = false;
		}
		wcam_wr(wcam_csid, WCAM_CSID_BUF_MASK, 0u);
		wcam_wr(wcam_csid, WCAM_CSID_BUF_CLEAR, WCAM_RDI0_DONE);
		wcam_wr(wcam_csid, WCAM_CSID_RX_MASK, 0u);
		wcam_wr(wcam_csid, WCAM_CSID_PATH_MASK, 0u);
		wcam_wr(wcam_csid, WCAM_CSID_TOP_MASK, 0u);
		wcam_wr(wcam_csid, WCAM_CSID_IRQ_CMD, 1u);
		wcam_submitted = false;
		wcam_path_configured = false;
	}
	uint32_t fsr = 0;
	if (!wcam_smmu_release(&fsr)) {
		ok = false;
	} else if ((fsr & WCAM_SMMU_FSR_FAULT) != 0u) {
		ok = false;
	}
	if (wcam_sensor_powered) {
		reset_line(false);
		mclk_off();
		(void)supplies(false);
		ms(5);
		wcam_sensor_powered = false;
	}
	wcam_phy4_down();
	wcam_cpas_teardown();
	if (!wcam_clocks_down()) {
		ok = false;
	}
	return ok;
}

/* ---- waffle_cam=5: unattended SM8650 IMX615 hardware frame capture self-test ------------------------ */

static void
wcam_capture_selftest(void)
{
	const struct wcam_power *pwr = NULL;
	const struct wcam_reg *regs = NULL;
	const struct wcam_tab *t = tab_load(&pwr, &regs);
	if (t == NULL) {
		return;
	}
	uint32_t dma_bytes = wcam_calc_dma_bytes(t->width, t->height, &wcam_stride);
	if (dma_bytes == 0u) {
		say("capture selftest: unsupported geometry %ux%u\n", t->width, t->height);
		return;
	}
	wcam_dma_bytes = dma_bytes;
	if (!wcam_buf_alloc(1u) || !wcam_map_pipeline()) {
		return;
	}

	const struct wcam_reg *init = regs;
	const struct wcam_reg *mode = init + t->init_count;
	const struct wcam_reg *on = mode + t->mode_count;
	const struct wcam_reg *off = on + t->on_count;
	uint32_t target_frames = wcam_boot_frames;
	if (target_frames == 0u) {
		target_frames = 3u;
	} else if (target_frames > 16u) {
		target_frames = 16u;
	}

	say("capture selftest (waffle_cam=5): %ux%u stride=%u dma=%u frames=%u settle=%u\n",
	    t->width, t->height, wcam_stride, wcam_dma_bytes, target_frames, wcam_boot_settle);

	if (!wcam_clocks_up()) {
		say("capture selftest: SM8650 clocks_up failed\n");
		goto cleanup;
	}
	if (!wcam_cpas_setup()) {
		say("capture selftest: CPAS setup failed\n");
		goto cleanup;
	}
	if (!wcam_phy4_up(wcam_boot_settle)) {
		say("capture selftest: CSIPHY4 bring-up failed\n");
		goto cleanup;
	}
	wcam_sensor_powered = true;
	if (!tab_power_up(pwr, t->pwrup_count)) {
		say("capture selftest: sensor power-up failed\n");
		goto cleanup;
	}
	(void)i2c_recover();

	uint16_t id = 0;
	if (!sensor_read16((uint8_t)t->slave, (uint16_t)t->id_reg, &id) || id != t->id) {
		say("capture selftest: ID mismatch at %#04x: got %#06x want %#06x\n", t->slave, id, t->id);
		goto cleanup;
	}
	wcam_front_chip_id = id;
	if (!tab_write(t, init, t->init_count, "init") || !tab_write(t, mode, t->mode_count, "mode")) {
		goto cleanup;
	}

	bzero((void *)wcam_buf_vbase, wcam_dma_bytes);
	FlushPoC_DcacheRegion(wcam_buf_vbase, wcam_dma_bytes);

	if (!wcam_csid_configure(t, wcam_buf_pbase[0])) {
		say("capture selftest: CSID/VFE-lite0 configure failed\n");
		goto cleanup;
	}
	if (!wcam_smmu_configure()) {
		say("capture selftest: apps_smmu SID 0x0800/0x20 configure failed\n");
		goto cleanup;
	}

	/* Arm WM0 + RDI0 atomically before sensor stream-on */
	wcam_submitted = true;
#ifdef KERNEL
	boolean_t istate = ml_set_interrupts_enabled(FALSE);
#endif
	wcam_wr(wcam_csid, WCAM_WM0_ADDR, (uint32_t)(wcam_buf_pbase[0] >> 8));
	wcam_wr(wcam_csid, WCAM_WM0_CFG, 1u);
	wcam_wr(wcam_csid, WCAM_CSID_RUP_AUP, WCAM_RUP_AUP_RDI0);
	wcam_wr(wcam_csid, WCAM_CSID_PATH_CTRL, 1u);
#ifdef KERNEL
	ml_set_interrupts_enabled(istate);
#endif

	wcam_sensor_streaming = true;
	if (!tab_write(t, on, t->on_count, "stream on")) {
		goto cleanup;
	}

	uint32_t ok_frames = 0;
	for (uint32_t f = 0; f < target_frames; f++) {
		struct wcam_wait_result res;
		uint8_t fcnt = 0;
		wcam_wait_frame(wcam_buf_pbase[0], &res);
		(void)sensor_read8((uint8_t)t->slave, SONY_FRAME_COUNT, &fcnt);
		if (res.error != 0) {
			say("frame %u/%u FAILED err=%d fcnt=%u buf=%#x consumed=%#x(want %#x) "
			    "top=%#x rx=%#x path=%#x ovf=%#x oob=%#x wm_cfg=%#x fifo=%#x dbg0=%#x dbg1=%#x\n",
			    f + 1u, target_frames, res.error, fcnt, res.buf_irq, res.consumed_addr,
			    (uint32_t)(wcam_buf_pbase[0] >> 8), res.top_irq, res.rx_irq, res.path_irq,
			    res.bus_ovf, res.bus_oob, wcam_rd(wcam_csid, WCAM_WM0_CFG),
			    wcam_rd(wcam_csid, WCAM_WM0_FIFO), wcam_rd(wcam_csid, WCAM_WM0_DBG0),
			    wcam_rd(wcam_csid, WCAM_WM0_DBG1));
			break;
		}
		FlushPoC_DcacheRegion(wcam_buf_vbase, wcam_dma_bytes);
		struct wcam_frame_stats st;
		wcam_compute_raw10_stats((const uint8_t *)wcam_buf_vbase, t->width, t->height, wcam_stride, &st);
		say("frame %u/%u OK fcnt=%u buf=%#x consumed=%#x top=%#x rx=%#x path=%#x "
		    "nz=%u.%u%% (%u/%u) mean=%u min=%u max=%u row_var=%u distinct=%u\n",
		    f + 1u, target_frames, fcnt, res.buf_irq, res.consumed_addr, res.top_irq,
		    res.rx_irq, res.path_irq, st.nonzero_permille / 10u, st.nonzero_permille % 10u,
		    st.nonzero, st.samples, st.mean_px, st.min_px, st.max_px,
		    st.row_var_mean, st.distinct_luma);
		ok_frames++;
		if (f + 1u < target_frames) {
			wcam_wr(wcam_csid, WCAM_CSID_BUF_CLEAR, WCAM_RDI0_DONE);
			wcam_wr(wcam_csid, WCAM_CSID_IRQ_CMD, 1u);
			wcam_wr(wcam_csid, WCAM_WM0_ADDR, (uint32_t)(wcam_buf_pbase[0] >> 8));
			wcam_wr(wcam_csid, WCAM_CSID_RUP_AUP, WCAM_RUP_AUP_RDI0);
		}
	}
	say("capture selftest summary: %u/%u frames captured cleanly\n", ok_frames, target_frames);

cleanup:
	{
		bool clean = wcam_pipeline_stop(t, off, true);
		say("capture selftest teardown: %s\n", clean ? "clean" : "HELD/incomplete");
	}
	show("after selftest");
}

/* ---- Rear triple-camera hardware table & safe read-only ID probe (waffle_cam_rear=1) ---------------- */

struct wcam_rail_spec {
	const char *name;
	uint32_t mv;
};

struct wcam_rear_sensor {
	const char *name;
	uint8_t cell_index;
	uint8_t cci_idx;            /* 0 = CCI0 (0x0ac15000), 1 = CCI1 (0x0ac16000) */
	uint8_t cci_master;         /* 0 or 1 */
	uint8_t csiphy_idx;
	uint8_t slave7;             /* 7-bit I2C address */
	uint16_t id_reg;
	uint16_t expected_id;
	uint16_t sda_pin, scl_pin;
	uint16_t mclk_pin, reset_pin;
	uint32_t mclk_rcg, mclk_cbcr;
	uint8_t rail_count;
	struct wcam_rail_spec rails[6];
};

/*
 * Verified against OnePlus 12 live-dts.txt and dmesg-coloros.txt:
 *   slot 0: Sony LYT-808    (main, CCI0 M1 GPIO115/116, CSIPHY1, MCLK1 GPIO101, RST1 GPIO82,  0x1a, id 0x9186)
 *   slot 1: Sony IMX581     (uw,   CCI0 M0 GPIO113/114, CSIPHY2, MCLK2 GPIO102, RST2 GPIO14,  0x1a, id 0x0581)
 *   slot 2: OV64B40         (tele, CCI1 M0 GPIO117/118, CSIPHY0, MCLK3 GPIO103, RST3 GPIO109, 0x10, id 0x6442)
 */
static const struct wcam_rear_sensor wcam_rear_sensors[] = {
	{
		.name = "LYT-808 (rear-main)",
		.cell_index = 0u, .cci_idx = 0u, .cci_master = 1u, .csiphy_idx = 1u,
		.slave7 = 0x1au, .id_reg = 0x0016u, .expected_id = 0x9186u,
		.sda_pin = 115u, .scl_pin = 116u,
		.mclk_pin = 101u, .reset_pin = 82u,
		.mclk_rcg = WCAM_CC_MCLK1_CMD, .mclk_cbcr = WCAM_CC_MCLK1_CBCR,
		.rail_count = 4u,
		.rails = {
			{ "ldon3", 1800u },     /* cam_vio */
			{ "ldom6", 1800u },     /* cam_vana (1.8 V) */
			{ "ldom3", 2800u },     /* cam_v_custom1 (2.8 V AVDD) */
			{ "ldom1", 1100u },     /* cam_vdig (1.1 V) */
		},
	},
	{
		.name = "IMX581 (rear-uw)",
		.cell_index = 1u, .cci_idx = 0u, .cci_master = 0u, .csiphy_idx = 2u,
		.slave7 = 0x1au, .id_reg = 0x0016u, .expected_id = 0x0581u,
		.sda_pin = 113u, .scl_pin = 114u,
		.mclk_pin = 102u, .reset_pin = 14u,
		.mclk_rcg = WCAM_CC_MCLK2_CMD, .mclk_cbcr = WCAM_CC_MCLK2_CBCR,
		.rail_count = 4u,
		.rails = {
			{ "ldon3", 1800u },     /* cam_vio */
			{ "ldom4", 2900u },     /* cam_vana (2.9 V) */
			{ "ldon6", 1800u },     /* cam_v_custom1 (1.8 V) */
			{ "ldom2", 1100u },     /* cam_vdig (1.1 V) */
		},
	},
	{
		.name = "OV64B40 (rear-tele)",
		.cell_index = 2u, .cci_idx = 1u, .cci_master = 0u, .csiphy_idx = 0u,
		.slave7 = 0x10u, .id_reg = 0x300bu, .expected_id = 0x6442u,
		.sda_pin = 117u, .scl_pin = 118u,
		.mclk_pin = 103u, .reset_pin = 109u,
		.mclk_rcg = WCAM_CC_MCLK3_CMD, .mclk_cbcr = WCAM_CC_MCLK3_CBCR,
		.rail_count = 4u,
		.rails = {
			{ "ldon3", 1800u },     /* cam_vio */
			{ "ldon4", 2800u },     /* cam_vana (2.8 V) */
			{ "ldon5", 2800u },     /* cam_v_custom1 (2.8 V) */
			{ "ldon1", 1100u },     /* cam_vdig (1.1 V) */
		},
	},
};

/* Parameterized GPIO open-drain bit-bang I2C for rear sensors (fallback if CCI hardware not used). */
static void
wcam_od_sda(uint16_t pin, bool high)
{
	if (high) {
		wr(GPIO_CFG(pin), od_input_cfg(pin));
	} else {
		wr(GPIO_IO(pin), 0u);
		wr(GPIO_CFG(pin), od_low_cfg(pin));
	}
}

static bool
wcam_od_scl_high(uint16_t pin)
{
	wr(GPIO_CFG(pin), od_input_cfg(pin));
	for (unsigned i = 0; i < 250u; i++) {
		if (gpio_in(pin)) {
			i2c_delay();
			return true;
		}
		delay_for_interval(1, NSEC_PER_USEC);
	}
	return gpio_in(pin);
}

static void
wcam_od_scl_low(uint16_t pin)
{
	wr(GPIO_IO(pin), 0u);
	wr(GPIO_CFG(pin), od_low_cfg(pin));
	i2c_delay();
}

static bool
wcam_od_start(uint16_t sda, uint16_t scl)
{
	wcam_od_sda(sda, true);
	if (!wcam_od_scl_high(scl) || !gpio_in(sda)) {
		return false;
	}
	wcam_od_sda(sda, false);
	i2c_delay();
	wcam_od_scl_low(scl);
	return true;
}

static bool
wcam_od_stop(uint16_t sda, uint16_t scl)
{
	wcam_od_sda(sda, false);
	i2c_delay();
	bool ok = wcam_od_scl_high(scl);
	wcam_od_sda(sda, true);
	i2c_delay();
	return ok;
}

static bool
wcam_od_tx(uint16_t sda, uint16_t scl, uint8_t b)
{
	for (int bit = 7; bit >= 0; bit--) {
		wcam_od_sda(sda, ((b >> bit) & 1u) != 0u);
		i2c_delay();
		if (!wcam_od_scl_high(scl)) {
			wcam_od_scl_low(scl);
			return false;
		}
		wcam_od_scl_low(scl);
	}
	wcam_od_sda(sda, true);
	i2c_delay();
	if (!wcam_od_scl_high(scl)) {
		wcam_od_scl_low(scl);
		return false;
	}
	bool ack = !gpio_in(sda);
	wcam_od_scl_low(scl);
	return ack;
}

static bool
wcam_od_rx(uint16_t sda, uint16_t scl, bool ack, uint8_t *out)
{
	uint8_t v = 0;
	wcam_od_sda(sda, true);
	for (int bit = 7; bit >= 0; bit--) {
		i2c_delay();
		if (!wcam_od_scl_high(scl)) {
			wcam_od_scl_low(scl);
			return false;
		}
		if (gpio_in(sda)) {
			v |= (uint8_t)(1u << bit);
		}
		wcam_od_scl_low(scl);
	}
	wcam_od_sda(sda, !ack);
	i2c_delay();
	bool ok = wcam_od_scl_high(scl);
	wcam_od_scl_low(scl);
	wcam_od_sda(sda, true);
	if (!ok) {
		return false;
	}
	*out = v;
	return true;
}

static bool
wcam_od_write(uint16_t sda, uint16_t scl, uint8_t slave7, uint16_t reg, uint16_t value, uint8_t bytes)
{
	if (!wcam_od_start(sda, scl)) {
		return false;
	}
	bool ok = wcam_od_tx(sda, scl, (uint8_t)(slave7 << 1)) &&
	    wcam_od_tx(sda, scl, (uint8_t)(reg >> 8)) &&
	    wcam_od_tx(sda, scl, (uint8_t)reg);
	if (ok && bytes == 2u) {
		ok = wcam_od_tx(sda, scl, (uint8_t)(value >> 8));
	}
	ok = ok && wcam_od_tx(sda, scl, (uint8_t)value);
	return wcam_od_stop(sda, scl) && ok;
}

static bool
wcam_od_write_reg8(uint16_t sda, uint16_t scl, uint8_t slave7, uint8_t reg, uint16_t value, uint8_t bytes)
{
	if ((bytes != 1u && bytes != 2u) || !wcam_od_start(sda, scl)) {
		return false;
	}
	bool ok = wcam_od_tx(sda, scl, (uint8_t)(slave7 << 1)) &&
	    wcam_od_tx(sda, scl, reg);
	if (ok && bytes == 2u) {
		ok = wcam_od_tx(sda, scl, (uint8_t)(value >> 8));
	}
	ok = ok && wcam_od_tx(sda, scl, (uint8_t)value);
	return wcam_od_stop(sda, scl) && ok;
}

static bool
wcam_od_read16(uint16_t sda, uint16_t scl, uint8_t slave7, uint16_t reg, uint16_t *out)
{
	uint8_t hi = 0, lo = 0;
	if (!wcam_od_start(sda, scl)) {
		return false;
	}
	bool ok = wcam_od_tx(sda, scl, (uint8_t)(slave7 << 1)) &&
	    wcam_od_tx(sda, scl, (uint8_t)(reg >> 8)) &&
	    wcam_od_tx(sda, scl, (uint8_t)reg) &&
	    wcam_od_start(sda, scl) &&
	    wcam_od_tx(sda, scl, (uint8_t)((slave7 << 1) | 1u)) &&
	    wcam_od_rx(sda, scl, true, &hi) &&
	    wcam_od_rx(sda, scl, false, &lo);
	ok = wcam_od_stop(sda, scl) && ok;
	if (ok) {
		*out = (uint16_t)(((uint16_t)hi << 8) | lo);
	}
	return ok;
}

static bool
wcam_od_read8(uint16_t sda, uint16_t scl, uint8_t slave7, uint8_t reg, uint8_t *out)
{
	uint8_t val = 0;
	if (!wcam_od_start(sda, scl)) {
		return false;
	}
	bool ok = wcam_od_tx(sda, scl, (uint8_t)(slave7 << 1)) &&
	    wcam_od_tx(sda, scl, reg) &&
	    wcam_od_start(sda, scl) &&
	    wcam_od_tx(sda, scl, (uint8_t)((slave7 << 1) | 1u)) &&
	    wcam_od_rx(sda, scl, false, &val);
	ok = wcam_od_stop(sda, scl) && ok;
	if (ok) {
		*out = val;
	}
	return ok;
}

static bool
wcam_od_read_bytes(uint16_t sda, uint16_t scl, uint8_t slave7, uint16_t reg, uint8_t *out, uint32_t count)
{
	if (out == NULL || count == 0u || !wcam_od_start(sda, scl)) {
		return false;
	}
	if (!wcam_od_tx(sda, scl, (uint8_t)(slave7 << 1)) ||
	    !wcam_od_tx(sda, scl, (uint8_t)(reg >> 8)) ||
	    !wcam_od_tx(sda, scl, (uint8_t)reg) ||
	    !wcam_od_start(sda, scl) ||
	    !wcam_od_tx(sda, scl, (uint8_t)((slave7 << 1) | 1u))) {
		(void)wcam_od_stop(sda, scl);
		return false;
	}
	bool ok = true;
	for (uint32_t i = 0u; i < count; i++) {
		if (!wcam_od_rx(sda, scl, i + 1u < count, &out[i])) {
			ok = false;
			break;
		}
	}
	return wcam_od_stop(sda, scl) && ok;
}

/* SM8650 CCI0/CCI1 hardware Master 0 / Master 1 16-bit read (19.2 MHz XO -> 400 kHz Fast-Mode) */
static bool
wcam_cci_init(vm_offset_t base, uint8_t master)
{
	if (base == 0 || master > 1u) {
		return false;
	}
	uint32_t ver = wcam_rd(base, WCAM_CCI_HW_VERSION);
	if (ver == 0u || ver == UINT32_MAX) {
		return false;
	}
	wcam_wr(base, WCAM_CCI_IRQ_MASK0, 0u);
	wcam_wr(base, WCAM_CCI_IRQ_CLEAR0, UINT32_MAX);
	wcam_wr(base, WCAM_CCI_IRQ_GLOBAL_CLEAR, 1u);
	wcam_wr(base, WCAM_CCI_RESET_CMD, WCAM_CCI_RESET_ALL);
	wcam_wr(base, WCAM_CCI_RESET_CMD, 1u);
	if (!wcam_poll(base, WCAM_CCI_IRQ_STATUS0, WCAM_CCI_IRQ_RST_DONE, WCAM_CCI_IRQ_RST_DONE, 100000u)) {
		return false;
	}
	wcam_wr(base, WCAM_CCI_IRQ_CLEAR0, UINT32_MAX);
	wcam_wr(base, WCAM_CCI_IRQ_GLOBAL_CLEAR, 1u);
	wcam_wr(base, WCAM_CCI_M_SCL_CTL(master), (20u << 16) | 28u);
	wcam_wr(base, WCAM_CCI_M_SDA_CTL0(master), (25u << 16) | 29u);
	wcam_wr(base, WCAM_CCI_M_SDA_CTL1(master), (10u << 16) | 18u);
	wcam_wr(base, WCAM_CCI_M_SDA_CTL2(master), 14u);
	wcam_wr(base, WCAM_CCI_M_MISC_CTL(master), 1u);
	return true;
}

static bool
wcam_cci_write(vm_offset_t base, uint8_t master, uint8_t slave7, uint16_t reg, uint16_t value, uint8_t bytes)
{
	if (base == 0 || master > 1u || (bytes != 1u && bytes != 2u)) {
		return false;
	}
	wcam_wr(base, WCAM_CCI_IRQ_CLEAR0, UINT32_MAX);
	wcam_wr(base, WCAM_CCI_IRQ_GLOBAL_CLEAR, 1u);

	uint32_t set_param = 0x01u | ((uint32_t)(slave7 & 0x7fu) << 4) | (1u << 16);
	uint32_t len = 2u + (uint32_t)bytes;
	/* The low nibble is CCI I2C_WRITE, as for the address phase of a read. */
	uint32_t wr0 = 0x09u | (len << 4) | (((uint32_t)(reg >> 8) & 0xffu) << 8) |
	    (((uint32_t)reg & 0xffu) << 16);
	uint32_t wr1 = 0u;
	uint32_t exec_cnt;
	if (bytes == 1u) {
		wr0 |= ((uint32_t)value & 0xffu) << 24;
		exec_cnt = 3u;
	} else {
		wr0 |= (((uint32_t)(value >> 8) & 0xffu) << 24);
		wr1 = (uint32_t)value & 0xffu;
		exec_cnt = 4u;
	}
	uint32_t rep_cmd = 0x108u;

	wcam_wr(base, WCAM_CCI_M_Q0_EXEC_CNT(master), exec_cnt);
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), set_param);
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), wr0);
	if (bytes == 2u) {
		wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), wr1);
	}
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), rep_cmd);
	wcam_wr(base, WCAM_CCI_M_Q0_CTRL(master), 0u);
	wcam_wr(base, WCAM_CCI_QUEUE_START, WCAM_CCI_M_Q0_START(master));

	uint32_t done_mask = WCAM_CCI_M_Q0_REPORT(master);
	uint32_t err_mask = WCAM_CCI_M_ERROR(master);
	for (uint32_t i = 0; i < 250u; i++) {
		uint32_t irq = wcam_rd(base, WCAM_CCI_IRQ_STATUS0);
		if (irq == UINT32_MAX || (irq & err_mask) != 0u) {
			return false;
		}
		if ((irq & done_mask) == done_mask) {
			return true;
		}
		delay_for_interval(10, NSEC_PER_USEC);
	}
	return false;
}

static bool
wcam_cci_write_reg8(vm_offset_t base, uint8_t master, uint8_t slave7, uint8_t reg, uint16_t value, uint8_t bytes)
{
	if (base == 0 || master > 1u || (bytes != 1u && bytes != 2u)) {
		return false;
	}
	wcam_wr(base, WCAM_CCI_IRQ_CLEAR0, UINT32_MAX);
	wcam_wr(base, WCAM_CCI_IRQ_GLOBAL_CLEAR, 1u);

	uint32_t set_param = 0x01u | ((uint32_t)(slave7 & 0x7fu) << 4) | (1u << 16);
	uint32_t len = 1u + (uint32_t)bytes;
	uint32_t wr0 = 0x09u | (len << 4) | ((uint32_t)reg << 8);
	if (bytes == 1u) {
		wr0 |= ((uint32_t)value & 0xffu) << 16;
	} else {
		wr0 |= (((uint32_t)(value >> 8) & 0xffu) << 16) | (((uint32_t)value & 0xffu) << 24);
	}
	uint32_t rep_cmd = 0x108u;

	wcam_wr(base, WCAM_CCI_M_Q0_EXEC_CNT(master), 3u);
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), set_param);
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), wr0);
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), rep_cmd);
	wcam_wr(base, WCAM_CCI_M_Q0_CTRL(master), 0u);
	wcam_wr(base, WCAM_CCI_QUEUE_START, WCAM_CCI_M_Q0_START(master));

	uint32_t done_mask = WCAM_CCI_M_Q0_REPORT(master);
	uint32_t err_mask = WCAM_CCI_M_ERROR(master);
	for (uint32_t i = 0; i < 250u; i++) {
		uint32_t irq = wcam_rd(base, WCAM_CCI_IRQ_STATUS0);
		if (irq == UINT32_MAX || (irq & err_mask) != 0u) {
			return false;
		}
		if ((irq & done_mask) == done_mask) {
			return true;
		}
		delay_for_interval(10, NSEC_PER_USEC);
	}
	return false;
}

static bool
wcam_cci_write_batch(vm_offset_t base, uint8_t master, uint8_t slave7,
    const struct wcam_reg *r, uint32_t count)
{
	if (base == 0 || master > 1u || count == 0u) {
		return false;
	}
	uint32_t words[62];
	uint32_t nw = 0u;
	words[nw++] = 0x01u | ((uint32_t)(slave7 & 0x7fu) << 4) | (1u << 16);
	for (uint32_t i = 0; i < count; i++) {
		uint32_t bytes = r[i].bytes;
		uint32_t len = 2u + bytes;
		uint32_t wr0 = 0x09u | (len << 4) | (((uint32_t)(r[i].addr >> 8) & 0xffu) << 8) |
		    (((uint32_t)r[i].addr & 0xffu) << 16);
		if (bytes == 1u) {
			wr0 |= ((uint32_t)r[i].value & 0xffu) << 24;
			words[nw++] = wr0;
		} else {
			wr0 |= ((uint32_t)(r[i].value >> 8) & 0xffu) << 24;
			words[nw++] = wr0;
			words[nw++] = (uint32_t)r[i].value & 0xffu;
		}
	}
	words[nw++] = 0x108u;

	wcam_wr(base, WCAM_CCI_IRQ_CLEAR0, UINT32_MAX);
	wcam_wr(base, WCAM_CCI_IRQ_GLOBAL_CLEAR, 1u);
	wcam_wr(base, WCAM_CCI_M_Q0_EXEC_CNT(master), nw);
	for (uint32_t i = 0; i < nw; i++) {
		wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), words[i]);
	}
	wcam_wr(base, WCAM_CCI_M_Q0_CTRL(master), 0u);
	wcam_wr(base, WCAM_CCI_QUEUE_START, WCAM_CCI_M_Q0_START(master));

	uint32_t done_mask = WCAM_CCI_M_Q0_REPORT(master);
	uint32_t err_mask = WCAM_CCI_M_ERROR(master);
	for (uint32_t i = 0; i < 1000u; i++) {
		uint32_t irq = wcam_rd(base, WCAM_CCI_IRQ_STATUS0);
		if (irq == UINT32_MAX || (irq & err_mask) != 0u) {
			return false;
		}
		if ((irq & done_mask) == done_mask) {
			return true;
		}
		delay_for_interval(10, NSEC_PER_USEC);
	}
	return false;
}

static bool
wcam_cci_read16(vm_offset_t base, uint8_t master, uint8_t slave7, uint16_t reg, uint16_t *out)
{
	if (base == 0 || master > 1u) {
		return false;
	}
	wcam_wr(base, WCAM_CCI_IRQ_CLEAR0, UINT32_MAX);
	wcam_wr(base, WCAM_CCI_IRQ_GLOBAL_CLEAR, 1u);
	uint32_t stale = wcam_rd(base, WCAM_CCI_M_READ_LEVEL(master));
	if (stale > 64u) {
		return false;
	}
	for (uint32_t i = 0; i < stale; i++) {
		(void)wcam_rd(base, WCAM_CCI_M_READ_DATA(master));
	}
	uint32_t set_param = 0x01u | ((uint32_t)(slave7 & 0x7fu) << 4) | (1u << 16);
	uint32_t wr_addr = 0x09u | (2u << 4) | (((uint32_t)(reg >> 8) & 0xffu) << 8) |
	    (((uint32_t)reg & 0xffu) << 16);
	uint32_t rd_cmd = 0x0au | (2u << 4);
	uint32_t rep_cmd = 0x108u;

	wcam_wr(base, WCAM_CCI_M_Q0_EXEC_CNT(master), 4u);
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), set_param);
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), wr_addr);
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), rd_cmd);
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), rep_cmd);
	wcam_wr(base, WCAM_CCI_M_Q0_CTRL(master), 0u);
	wcam_wr(base, WCAM_CCI_QUEUE_START, WCAM_CCI_M_Q0_START(master));

	uint32_t done_mask = WCAM_CCI_M_RD_DONE(master) | WCAM_CCI_M_Q0_REPORT(master);
	uint32_t err_mask = WCAM_CCI_M_ERROR(master);
	for (uint32_t i = 0; i < 250u; i++) {
		uint32_t irq = wcam_rd(base, WCAM_CCI_IRQ_STATUS0);
		if (irq == UINT32_MAX || (irq & err_mask) != 0u) {
			return false;
		}
		if ((irq & done_mask) == done_mask) {
			if (wcam_rd(base, WCAM_CCI_M_READ_LEVEL(master)) == 1u) {
				uint32_t raw = wcam_rd(base, WCAM_CCI_M_READ_DATA(master));
				*out = (uint16_t)((raw & 0xff00u) | ((raw >> 16) & 0xffu));
				return true;
			}
			return false;
		}
		delay_for_interval(10, NSEC_PER_USEC);
	}
	return false;
}

static bool
wcam_cci_read8(vm_offset_t base, uint8_t master, uint8_t slave7, uint8_t reg, uint8_t *out)
{
	if (base == 0 || master > 1u || out == NULL) {
		return false;
	}
	wcam_wr(base, WCAM_CCI_IRQ_CLEAR0, UINT32_MAX);
	wcam_wr(base, WCAM_CCI_IRQ_GLOBAL_CLEAR, 1u);
	uint32_t stale = wcam_rd(base, WCAM_CCI_M_READ_LEVEL(master));
	if (stale > 64u) {
		return false;
	}
	for (uint32_t i = 0; i < stale; i++) {
		(void)wcam_rd(base, WCAM_CCI_M_READ_DATA(master));
	}
	uint32_t set_param = 0x01u | ((uint32_t)(slave7 & 0x7fu) << 4) | (1u << 16);
	uint32_t wr_addr = 0x09u | (1u << 4) | ((uint32_t)reg << 8);
	uint32_t rd_cmd = 0x0au | (1u << 4);
	uint32_t rep_cmd = 0x108u;

	wcam_wr(base, WCAM_CCI_M_Q0_EXEC_CNT(master), 4u);
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), set_param);
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), wr_addr);
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), rd_cmd);
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), rep_cmd);
	wcam_wr(base, WCAM_CCI_M_Q0_CTRL(master), 0u);
	wcam_wr(base, WCAM_CCI_QUEUE_START, WCAM_CCI_M_Q0_START(master));

	uint32_t done_mask = WCAM_CCI_M_RD_DONE(master) | WCAM_CCI_M_Q0_REPORT(master);
	uint32_t err_mask = WCAM_CCI_M_ERROR(master);
	for (uint32_t i = 0; i < 250u; i++) {
		uint32_t irq = wcam_rd(base, WCAM_CCI_IRQ_STATUS0);
		if (irq == UINT32_MAX || (irq & err_mask) != 0u) {
			/* Recover CCI master queue cleanly on NACK so subsequent VCM/sensor transfers succeed. */
			(void)wcam_cci_init(base, master);
			return false;
		}
		if ((irq & done_mask) == done_mask) {
			if (wcam_rd(base, WCAM_CCI_M_READ_LEVEL(master)) == 1u) {
				uint32_t raw = wcam_rd(base, WCAM_CCI_M_READ_DATA(master));
				/* Word 0 lane 0 is echoed SID; lane 1 is first read data byte. */
				*out = (uint8_t)((raw >> 8) & 0xffu);
				return true;
			}
			(void)wcam_cci_init(base, master);
			return false;
		}
		delay_for_interval(10, NSEC_PER_USEC);
	}
	(void)wcam_cci_init(base, master);
	return false;
}

/* Read `count` (1..15) bytes from a 16-bit register address over SM8650 CCI hardware master. */
static bool
wcam_cci_read_bytes(vm_offset_t base, uint8_t master, uint8_t slave7, uint16_t reg, uint8_t *out, uint32_t count)
{
	if (base == 0 || master > 1u || out == NULL || count == 0u || count > 15u) {
		return false;
	}
	wcam_wr(base, WCAM_CCI_IRQ_CLEAR0, UINT32_MAX);
	wcam_wr(base, WCAM_CCI_IRQ_GLOBAL_CLEAR, 1u);
	uint32_t stale = wcam_rd(base, WCAM_CCI_M_READ_LEVEL(master));
	if (stale > 64u) {
		(void)wcam_cci_init(base, master);
		return false;
	}
	for (uint32_t i = 0u; i < stale; i++) {
		(void)wcam_rd(base, WCAM_CCI_M_READ_DATA(master));
	}
	if (wcam_rd(base, WCAM_CCI_M_READ_LEVEL(master)) != 0u) {
		(void)wcam_cci_init(base, master);
		return false;
	}
	uint32_t set_param = 0x01u | ((uint32_t)(slave7 & 0x7fu) << 4) | (1u << 16);
	uint32_t wr_addr = 0x09u | (2u << 4) | (((uint32_t)(reg >> 8) & 0xffu) << 8) |
	    (((uint32_t)reg & 0xffu) << 16);
	uint32_t rd_cmd = 0x0au | (count << 4);
	uint32_t rep_cmd = 0x108u;

	wcam_wr(base, WCAM_CCI_M_Q0_EXEC_CNT(master), 4u);
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), set_param);
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), wr_addr);
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), rd_cmd);
	wcam_wr(base, WCAM_CCI_M_Q0_LOAD_DATA(master), rep_cmd);
	wcam_wr(base, WCAM_CCI_M_Q0_CTRL(master), 0u);
	wcam_wr(base, WCAM_CCI_QUEUE_START, WCAM_CCI_M_Q0_START(master));

	uint32_t expected_words = (count + 1u + 3u) / 4u;
	uint32_t done_mask = WCAM_CCI_M_RD_DONE(master) | WCAM_CCI_M_Q0_REPORT(master);
	uint32_t err_mask = WCAM_CCI_M_ERROR(master);
	for (uint32_t i = 0u; i < 400u; i++) {
		uint32_t irq = wcam_rd(base, WCAM_CCI_IRQ_STATUS0);
		if (irq == UINT32_MAX || (irq & err_mask) != 0u) {
			(void)wcam_cci_init(base, master);
			return false;
		}
		if ((irq & done_mask) == done_mask) {
			if (wcam_rd(base, WCAM_CCI_M_READ_LEVEL(master)) == expected_words) {
				uint32_t byte_idx = 0u;
				for (uint32_t w = 0u; w < expected_words; w++) {
					uint32_t raw = wcam_rd(base, WCAM_CCI_M_READ_DATA(master));
					uint32_t start_lane = (w == 0u) ? 1u : 0u; /* word 0 lane 0 is echoed SID */
					for (uint32_t lane = start_lane; lane < 4u && byte_idx < count; lane++) {
						out[byte_idx++] = (uint8_t)((raw >> (lane * 8u)) & 0xffu);
					}
				}
				return byte_idx == count;
			}
			(void)wcam_cci_init(base, master);
			return false;
		}
		delay_for_interval(10, NSEC_PER_USEC);
	}
	(void)wcam_cci_init(base, master);
	return false;
}

static void
wcam_pin_reset(uint16_t pin, bool high)
{
	uint32_t cur = rd(GPIO_CFG(pin));
	uint32_t cfg = (cur & ~0x3ffu) | (1u << 9);   /* func 0, output, 2 mA, no pull; preserve bit 11 eGPIO flag */
	if (cam_claim_egpio && (cur & (1u << 11)) != 0u) {
		cfg |= (1u << 12);
	}
	wr(GPIO_IO(pin), high ? 2u : 0u);
	wr(GPIO_CFG(pin), cfg);
	delay_for_interval(5, NSEC_PER_USEC);
}

static bool
wcam_mclk_set(uint32_t rcg, uint32_t cbcr, uint16_t pin, bool on)
{
	if (!on) {
		wr(GPIO_CFG(pin), 1u);  /* GPIO pull-down input */
		wcam_wr(camcc, cbcr, wcam_rd(camcc, cbcr) & ~1u);
		return true;
	}
	if (!wcam_rcg_write(camcc, rcg, 1u, 2u) || !wcam_cbcr_enable(camcc, cbcr, true)) {
		return false;
	}
	wr(GPIO_CFG(pin), (1u << 2));   /* func 1 (cam_mclk / cam_aon_mclk2), 2 mA, no pull */
	return true;
}

static void
wcam_probe_rear_sensors(void)
{
	say("rear triple-camera read-only ID probe (waffle_cam_rear=%u)\n", wcam_boot_rear);
	if (!annibale_rpmh_arc_vote("mmcx.lvl", ANNIBALE_RPMPD_LEVEL_NOM) ||
	    !annibale_rpmh_arc_vote("mxc.lvl", ANNIBALE_RPMPD_LEVEL_NOM)) {
		say("rear probe: MMCX/MXC vote failed\n");
		return;
	}
	(void)wcam_cbcr_enable(gcc, GCC_CAMERA_AHB_CBCR, false);
	(void)wcam_cbcr_enable(gcc, GCC_CAMERA_XO_CBCR, true);
	(void)wcam_cbcr_enable(camcc, WCAM_CC_GDSC_CBCR, false);
	(void)wcam_rcg_write(camcc, WCAM_CC_XO_CMD, 1u, 2u);
	(void)wcam_rcg_write(camcc, WCAM_CC_SLOW_AHB_CMD, 1u, 2u);
	if (!gdsc_on()) {
		say("rear probe: titan_top GDSC failed\n");
		return;
	}
	(void)wcam_cbcr_enable(camcc, WCAM_CC_CPAS_AHB_CBCR, true);
	(void)wcam_cbcr_enable(camcc, WCAM_CC_CORE_AHB_CBCR, true);
	bool cci0_clk = wcam_rcg_write(camcc, WCAM_CC_CCI0_CMD, 1u, 2u) &&
	    wcam_cbcr_enable(camcc, WCAM_CC_CCI0_CBCR, true);
	bool cci1_clk = wcam_rcg_write(camcc, WCAM_CC_CCI1_CMD, 1u, 2u) &&
	    wcam_cbcr_enable(camcc, WCAM_CC_CCI1_CBCR, true);
	if (wcam_cci0 == 0) {
		wcam_cci0 = ml_io_map(WCAM_CCI0_PHYS, WCAM_CCI_SIZE);
	}
	if (wcam_cci1 == 0) {
		wcam_cci1 = ml_io_map(WCAM_CCI1_PHYS, WCAM_CCI_SIZE);
	}

	uint32_t matched = 0;
	for (size_t i = 0; i < sizeof(wcam_rear_sensors) / sizeof(wcam_rear_sensors[0]); i++) {
		const struct wcam_rear_sensor *s = &wcam_rear_sensors[i];
		uint32_t saved_sda = rd(GPIO_CFG(s->sda_pin));
		uint32_t saved_scl = rd(GPIO_CFG(s->scl_pin));
		bool pwr_ok = true;

		wcam_pin_reset(s->reset_pin, false);
		for (uint8_t r = 0; r < s->rail_count; r++) {
			pwr_ok = annibale_rpmh_regulator(s->rails[r].name, s->rails[r].mv,
			    true, ANNIBALE_RPMH_MODE_HPM) && pwr_ok;
			ms(1);
		}
		bool clk_ok = wcam_mclk_set(s->mclk_rcg, s->mclk_cbcr, s->mclk_pin, true);
		ms(2);
		wcam_pin_reset(s->reset_pin, true);
		ms(10);

		uint16_t id = 0;
		const char *bus = "none";
		bool got = false;
		vm_offset_t cci_base = (s->cci_idx == 0u) ? wcam_cci0 : wcam_cci1;
		bool cci_clk_ok = (s->cci_idx == 0u) ? cci0_clk : cci1_clk;

		if (cci_clk_ok && cci_base != 0) {
			/* Mux CCI pins to func 1, pull-up, 2 mA */
			wr(GPIO_CFG(s->sda_pin), (1u << 2) | 3u);
			wr(GPIO_CFG(s->scl_pin), (1u << 2) | 3u);
			delay_for_interval(50, NSEC_PER_USEC);
			if (wcam_cci_init(cci_base, s->cci_master) &&
			    wcam_cci_read16(cci_base, s->cci_master, s->slave7, s->id_reg, &id)) {
				got = true;
				bus = "CCI";
			}
		}
		if (!got) {
			/* Fallback: GPIO open-drain bit-bang I2C on the exact CCI pins */
			wcam_od_sda(s->sda_pin, true);
			(void)wcam_od_scl_high(s->scl_pin);
			delay_for_interval(50, NSEC_PER_USEC);
			if (wcam_od_read16(s->sda_pin, s->scl_pin, s->slave7, s->id_reg, &id)) {
				got = true;
				bus = "GPIO-OD";
			}
		}

		bool match = got && id == s->expected_id;
		if (match) {
			matched++;
			if (s->cell_index == 0u) {
				wcam_wide_chip_id = id;
			} else if (s->cell_index == 1u) {
				wcam_uw_chip_id = id;
			} else if (s->cell_index == 2u) {
				wcam_tele_chip_id = id;
			}
		}
		say("rear[%u] %s: pwr=%u mclk=%u bus=%s slave=%#04x reg=%#06x -> %s (%#06x, want %#06x)\n",
		    s->cell_index, s->name, pwr_ok ? 1u : 0u, clk_ok ? 1u : 0u, bus, s->slave7,
		    s->id_reg, match ? "MATCH" : (got ? "MISMATCH" : "NO-ACK"), id, s->expected_id);

		/* Safe power-down in reverse order */
		wcam_pin_reset(s->reset_pin, false);
		(void)wcam_mclk_set(s->mclk_rcg, s->mclk_cbcr, s->mclk_pin, false);
		for (int r = (int)s->rail_count - 1; r >= 0; r--) {
			(void)annibale_rpmh_regulator(s->rails[r].name, s->rails[r].mv,
			    false, ANNIBALE_RPMH_MODE_NONE);
		}
		wr(GPIO_CFG(s->sda_pin), saved_sda);
		wr(GPIO_CFG(s->scl_pin), saved_scl);
		ms(5);
	}
	say("rear probe summary: %u/%zu rear sensors matched\n",
	    matched, sizeof(wcam_rear_sensors) / sizeof(wcam_rear_sensors[0]));
}

/* ---- Rear main LYT-808 streaming self-test (waffle_cam_rear=2, fw/lyt808.tab) ----------------------- */

static const struct wcam_tab *
wcam_tab_load_named_opt(const char *name, const struct wcam_power **pwr, const struct wcam_reg **regs, bool quiet)
{
	const struct wcam_tab *t;
	uint64_t size = 0, need;
	int disk = -1;
	uint32_t nregs;

	t = (const struct wcam_tab *)annibale_image_file("fw", name, &size, &disk);
	if (t == NULL) {
		if (!quiet) {
			say("fw/%s is not on the RAM disk (extract from /odm/lib64/camera/*.bin via imx615_tab.py)\n", name);
		}
		return NULL;
	}
	if (size < sizeof(*t) || memcmp(t->magic, TAB_MAGIC, 8) != 0 || t->bytes != size ||
	    t->pwrup_count > 16u || t->init_count > 3072u || t->mode_count > 512u ||
	    t->on_count > 16u || t->off_count > 16u) {
		say("fw/%s (%llu bytes) is not a valid WCAMTAB1 table\n", name, (unsigned long long)size);
		return NULL;
	}
	nregs = t->init_count + t->mode_count + t->on_count + t->off_count;
	need = sizeof(*t) + (uint64_t)t->pwrup_count * sizeof(struct wcam_power) +
	    (uint64_t)nregs * sizeof(struct wcam_reg);
	if (need != size || t->slave > 0x7fu) {
		say("fw/%s: size mismatch (%llu vs %llu)\n", name, (unsigned long long)size,
		    (unsigned long long)need);
		return NULL;
	}
	*pwr = (const struct wcam_power *)(t + 1);
	*regs = (const struct wcam_reg *)(*pwr + t->pwrup_count);
	for (uint32_t i = 0; i < nregs; i++) {
		if ((*regs)[i].bytes < 1u || (*regs)[i].bytes > 2u || (*regs)[i].delay_us > 100000u) {
			say("fw/%s: invalid register entry %u\n", name, i);
			return NULL;
		}
	}
	say("fw/%s (disk %d): mode %u %ux%u at %u.%03u fps, %u lanes, dt %#x, pclk %u; "
	    "%u init, %u mode, %u on, %u off\n", name, disk, t->mode, t->width, t->height,
	    t->fps_milli / 1000u, t->fps_milli % 1000u, t->lanes, t->data_type,
	    t->output_pixel_clock, t->init_count, t->mode_count, t->on_count, t->off_count);
	return t;
}

static const struct wcam_tab *
wcam_tab_load_named(const char *name, const struct wcam_power **pwr, const struct wcam_reg **regs)
{
	return wcam_tab_load_named_opt(name, pwr, regs, false);
}

static bool
wcam_rear_reg_write(const struct wcam_rear_sensor *s, bool use_cci, uint8_t slave7,
    uint16_t reg, uint16_t value, uint8_t bytes)
{
	vm_offset_t cci_base = (s->cci_idx == 0u) ? wcam_cci0 : wcam_cci1;
	if (use_cci && cci_base != 0) {
		if (wcam_cci_write(cci_base, s->cci_master, slave7, reg, value, bytes)) {
			return true;
		}
		return wcam_cci_write(cci_base, s->cci_master, slave7, reg, value, bytes);
	}
	if (wcam_od_write(s->sda_pin, s->scl_pin, slave7, reg, value, bytes)) {
		return true;
	}
	return wcam_od_write(s->sda_pin, s->scl_pin, slave7, reg, value, bytes);
}

static bool
wcam_rear_reg_write8(const struct wcam_rear_sensor *s, bool use_cci, uint8_t slave7,
    uint8_t reg, uint16_t value, uint8_t bytes)
{
	vm_offset_t cci_base = (s->cci_idx == 0u) ? wcam_cci0 : wcam_cci1;
	if (use_cci && cci_base != 0) {
		if (wcam_cci_write_reg8(cci_base, s->cci_master, slave7, reg, value, bytes)) {
			return true;
		}
		return wcam_cci_write_reg8(cci_base, s->cci_master, slave7, reg, value, bytes);
	}
	if (wcam_od_write_reg8(s->sda_pin, s->scl_pin, slave7, reg, value, bytes)) {
		return true;
	}
	return wcam_od_write_reg8(s->sda_pin, s->scl_pin, slave7, reg, value, bytes);
}

static bool
wcam_rear_reg_read8(const struct wcam_rear_sensor *s, bool use_cci, uint8_t slave7,
    uint8_t reg, uint8_t *out)
{
	vm_offset_t cci_base = (s->cci_idx == 0u) ? wcam_cci0 : wcam_cci1;
	if (use_cci && cci_base != 0) {
		return wcam_cci_read8(cci_base, s->cci_master, slave7, reg, out);
	}
	return wcam_od_read8(s->sda_pin, s->scl_pin, slave7, reg, out);
}

static bool
wcam_rear_reg_read_bytes(const struct wcam_rear_sensor *s, bool use_cci, uint8_t slave7,
    uint16_t reg, uint8_t *out, uint32_t count)
{
	vm_offset_t cci_base = (s->cci_idx == 0u) ? wcam_cci0 : wcam_cci1;
	if (use_cci && cci_base != 0) {
		return wcam_cci_read_bytes(cci_base, s->cci_master, slave7, reg, out, count);
	}
	return wcam_od_read_bytes(s->sda_pin, s->scl_pin, slave7, reg, out, count);
}

static bool
wcam_rear_tab_write(const struct wcam_rear_sensor *s, bool use_cci, uint8_t slave7,
    const struct wcam_reg *r, uint32_t count, const char *what)
{
	vm_offset_t cci_base = (s->cci_idx == 0u) ? wcam_cci0 : wcam_cci1;
	uint32_t i = 0;
	while (i < count) {
		/* Never batch across sensor software reset (0x0103=0x01, e.g. OV64B40 init[0]):
		 * OmniVision/Sony sensors need >= 5 ms after SW reset before accepting PLL writes. */
		bool is_sw_reset = (r[i].addr == 0x0103u && r[i].value == 0x01u);
		if (use_cci && cci_base != 0 && r[i].delay_us == 0u && !is_sw_reset) {
			uint32_t bcnt = 0u, bwords = 2u; /* set_param + rep_cmd */
			while (i + bcnt < count && r[i + bcnt].delay_us == 0u &&
			    !(r[i + bcnt].addr == 0x0103u && r[i + bcnt].value == 0x01u)) {
				uint32_t need = (r[i + bcnt].bytes == 2u) ? 2u : 1u;
				if (bwords + need > 56u || bcnt >= 24u) {
					break;
				}
				bwords += need;
				bcnt++;
			}
			if (bcnt > 1u && wcam_cci_write_batch(cci_base, s->cci_master, slave7, &r[i], bcnt)) {
				i += bcnt;
				continue;
			}
		}
		if (!wcam_rear_reg_write(s, use_cci, slave7, r[i].addr, r[i].value, r[i].bytes)) {
			say("rear %s: reg %u/%u (%#06x = %#x) failed\n", what, i + 1u, count,
			    r[i].addr, r[i].value);
			return false;
		}
		uint32_t wait_us = r[i].delay_us;
		if (is_sw_reset && wait_us < 5000u) {
			wait_us = 5000u;
		}
		if (wait_us != 0u) {
			delay_for_interval(wait_us, NSEC_PER_USEC);
		}
		i++;
	}
	say("rear %s: %u registers written (%s)\n", what, count, use_cci ? "CCI-batch" : "GPIO-OD");
	return true;
}

static uint32_t wcam_rear_sda, wcam_rear_scl;
static uint8_t wcam_rear_rails;
static uint8_t wcam_rear_active_slot;
static bool wcam_rear_cci, wcam_rear_pins;
static bool wcam_subcam_probed_once;

#include "annibale_camera_waffle_rear.inc"

static inline vm_offset_t
wcam_rear_phy_base(uint8_t slot)
{
	switch (slot) {
	case WCAM_REAR_SLOT_MAIN_LYT808:
		return wcam_phy1;
	case WCAM_REAR_SLOT_UW_IMX581:
		return wcam_phy2;
	case WCAM_REAR_SLOT_TELE_OV64B40:
		return wcam_phy0;
	default:
		return 0;
	}
}

static inline uint32_t
wcam_rear_phy_sel(uint8_t slot)
{
	switch (slot) {
	case WCAM_REAR_SLOT_MAIN_LYT808:
		return 2u;      /* CSIPHY1 -> phy_sel 2 */
	case WCAM_REAR_SLOT_UW_IMX581:
		return 3u;      /* CSIPHY2 -> phy_sel 3 */
	case WCAM_REAR_SLOT_TELE_OV64B40:
		return 1u;      /* CSIPHY0 -> phy_sel 1 */
	default:
		return 2u;
	}
}

static inline uint32_t
wcam_rear_margin(uint8_t slot)
{
	switch (slot) {
	case WCAM_REAR_SLOT_UW_IMX581:
		return WCAM_IMX581_MARGIN;
	case WCAM_REAR_SLOT_TELE_OV64B40:
		return WCAM_OV64B40_MARGIN;
	default:
		return WCAM_IMX615_MARGIN;
	}
}

static inline uint32_t
wcam_rear_gain_max(uint8_t slot)
{
	switch (slot) {
	case WCAM_REAR_SLOT_UW_IMX581:
		return WCAM_IMX581_GAIN_MAX;
	case WCAM_REAR_SLOT_TELE_OV64B40:
		return WCAM_OV64B40_GAIN_MAX;
	default:
		return WCAM_IMX615_GAIN_MAX;
	}
}

static uint32_t wcam_rear_settle_override;

static inline uint32_t
wcam_rear_settle(const struct wcam_tab *t)
{
	if (wcam_rear_settle_override != 0u) {
		return wcam_rear_settle_override;
	}
	if (t == NULL) {
		return 63u;
	}
	if (t->id == 0x0581u) {
		return 46u;     /* IMX581 Mode 1: 4000x3000 @ 30fps (1287.5 Msps C-PHY, 1p5Gsps enhance 0x2e) */
	}
	if (t->id == 0x6442u) {
		return 53u;     /* OV64B40 Mode 21: 4096x3072 @ 30fps (1050.0 Msps C-PHY, 1p2Gsps enhance 0x35) */
	}
	switch (t->mode) {
	case 2u:
		return 25u;     /* Mode 2: 4096x3072 @ 60fps (2003.2 Msps C-PHY) */
	case 3u:
		return 45u;     /* Mode 3: 4096x2304 @ 30fps (2003.2 Msps C-PHY) */
	case 4u:
	case 26u:
		return 60u;     /* Mode 4/26: 4096x2304 @ 60fps (2003.2 Msps C-PHY) */
	case 21u:
		return 45u;     /* Mode 21: 4096x3072 @ 30fps (2003.2 Msps C-PHY) */
	case 7u:
		return 63u;     /* Mode 7: 1984x1488 @ 24fps (300 Msps C-PHY) */
	default:
		return 45u;
	}
}

static inline uint32_t
wcam_rear_line_ns(const struct wcam_tab *t)
{
	if (t == NULL || t->fps_milli == 0u || t->frame_length == 0u) {
		return 17507u;
	}
	uint64_t denom = (uint64_t)t->fps_milli * (uint64_t)t->frame_length;
	return (uint32_t)((1000000000000ULL + denom / 2ULL) / denom);
}

static bool
wcam_rear_supported(const struct wcam_tab *t)
{
	if (t == NULL || t->lanes != 3u || t->data_type != 0x2bu ||
	    !t->init_count || !t->mode_count || !t->on_count || !t->off_count) {
		return false;
	}
	/* Slot 1: Qtech IMX581 rear ultra-wide Mode 1 (4000x3000 @ 30fps, 1287.5 Msps C-PHY, settle=24) */
	if (t->slave == 0x1au && t->id_reg == 0x0016u && t->id == 0x0581u) {
		return t->mode == 1u && t->width == 4000u && t->height == 3000u &&
		    t->fps_milli == 30000u && t->line_length == 7872u &&
		    t->frame_length == 3706u && t->output_pixel_clock == 882858000u;
	}
	/* Slot 2: Sunny OV64B40 rear 3x telephoto Mode 21 (4096x3072 @ 30fps, 1050.0 Msps C-PHY, settle=36) */
	if (t->slave == 0x10u && t->id_reg == 0x300bu && t->id == 0x6442u) {
		return t->mode == 21u && t->width == 4096u && t->height == 3072u &&
		    t->fps_milli == 30000u && t->line_length == 1008u &&
		    t->frame_length == 3808u && t->output_pixel_clock == 720000000u;
	}
	/* Slot 0: Sunny LYT-808 rear main */
	if (t->slave != 0x1au || t->id_reg != 0x0016u || t->id != 0x9186u) {
		return false;
	}
	/* Mode 7: 1984x1488 @ 24fps (4x4 binned, 300 Msps C-PHY, settle=63) */
	if (t->mode == 7u && t->width == 1984u && t->height == 1488u &&
	    t->fps_milli == 24000u && t->line_length == 14976u &&
	    t->frame_length == 2380u && t->output_pixel_clock == 205710000u) {
		return true;
	}
	/* Mode 21: 4096x3072 @ 30fps (2x2 binned, 2003.2 Msps C-PHY, settle=45) */
	if (t->mode == 21u && t->width == 4096u && t->height == 3072u &&
	    t->fps_milli == 30000u && t->line_length == 9696u &&
	    t->frame_length == 7528u && t->output_pixel_clock == 1373620000u) {
		return true;
	}
	/* Mode 2: 4096x3072 @ 60fps (2x2 binned, 2003.2 Msps C-PHY, settle=25) */
	if (t->mode == 2u && t->width == 4096u && t->height == 3072u &&
	    t->fps_milli >= 59000u && t->fps_milli <= 61000u && t->line_length == 9696u &&
	    t->frame_length == 3764u && t->output_pixel_clock == 1373620000u) {
		return true;
	}
	/* Mode 3: 4096x2304 @ 30fps (2x2 binned 16:9, 2003.2 Msps C-PHY, settle=45) */
	if (t->mode == 3u && t->width == 4096u && t->height == 2304u &&
	    t->fps_milli >= 29000u && t->fps_milli <= 31000u && t->line_length == 9696u &&
	    t->frame_length == 7528u && t->output_pixel_clock == 1373620000u) {
		return true;
	}
	/* Mode 4/26: 4096x2304 @ 60fps (2x2 binned 4K60 16:9, 2003.2 Msps C-PHY, settle=60) */
	if ((t->mode == 4u || t->mode == 26u) && t->width == 4096u && t->height == 2304u &&
	    t->fps_milli >= 59000u && t->fps_milli <= 61000u && t->line_length == 9696u &&
	    t->frame_length == 3764u && t->output_pixel_clock == 1373620000u) {
		return true;
	}
	return false;
}

static bool
wcam_rear_begin(const struct wcam_tab *t, const struct wcam_reg *init)
{
	int slot_i = wcam_rear_slot_for_tab(t);
	if (slot_i < 0 || (size_t)slot_i >= sizeof(wcam_rear_sensors) / sizeof(wcam_rear_sensors[0])) {
		return false;
	}
	uint8_t slot = (uint8_t)slot_i;
	const struct wcam_rear_sensor *s = &wcam_rear_sensors[slot];
	vm_offset_t phy = wcam_rear_phy_base(slot);
	const struct wcam_reg *mode = init + t->init_count;
	bool cphy = wcam_tab_is_cphy(t);
	uint32_t sym_msps = cphy ? wcam_tab_cphy_msps(t) : 0u;
	bool high_bw = t != NULL && t->output_pixel_clock > 500000000u;
	if (!wcam_rear_supported(t) || phy == 0 || !wcam_clocks_up_for(high_bw) || !wcam_cpas_setup() ||
	    !wcam_phy_up(phy, s->csiphy_idx, wcam_rear_settle(t), cphy, sym_msps)) {
		return false;
	}
	wcam_rear_active_slot = slot;
	wcam_rear_sda = rd(GPIO_CFG(s->sda_pin));
	wcam_rear_scl = rd(GPIO_CFG(s->scl_pin));
	wcam_rear_pins = true;
	wcam_rear_cci = false;
	uint32_t cci_cmd = (s->cci_idx == 0u) ? WCAM_CC_CCI0_CMD : WCAM_CC_CCI1_CMD;
	uint32_t cci_cbcr = (s->cci_idx == 0u) ? WCAM_CC_CCI0_CBCR : WCAM_CC_CCI1_CBCR;
	bool cci_clk = wcam_rcg_write(camcc, cci_cmd, 1u, 2u) &&
	    wcam_cbcr_enable(camcc, cci_cbcr, true);
	if (s->cci_idx == 0u && wcam_cci0 == 0) {
		wcam_cci0 = ml_io_map(WCAM_CCI0_PHYS, WCAM_CCI_SIZE);
	} else if (s->cci_idx == 1u && wcam_cci1 == 0) {
		wcam_cci1 = ml_io_map(WCAM_CCI1_PHYS, WCAM_CCI_SIZE);
	}
	vm_offset_t cci_base = (s->cci_idx == 0u) ? wcam_cci0 : wcam_cci1;

	wcam_pin_reset(s->reset_pin, false);
	for (uint8_t r = 0; r < s->rail_count; r++) {
		if (!annibale_rpmh_regulator(s->rails[r].name, s->rails[r].mv, true, ANNIBALE_RPMH_MODE_HPM)) {
			return false;
		}
		wcam_rear_rails++;
		ms(1);
	}
	if (!wcam_mclk_set(s->mclk_rcg, s->mclk_cbcr, s->mclk_pin, true)) {
		return false;
	}
	ms(2);
	wcam_pin_reset(s->reset_pin, true);
	ms(10);

	uint16_t id = 0;
	if (cci_clk && cci_base != 0) {
		wr(GPIO_CFG(s->sda_pin), (1u << 2) | 3u);
		wr(GPIO_CFG(s->scl_pin), (1u << 2) | 3u);
		delay_for_interval(50, NSEC_PER_USEC);
		if (wcam_cci_init(cci_base, s->cci_master) &&
		    wcam_cci_read16(cci_base, s->cci_master, (uint8_t)t->slave, (uint16_t)t->id_reg, &id) &&
		    id == t->id) {
			wcam_rear_cci = true;
		}
	}
	if (!wcam_rear_cci) {
		wcam_od_sda(s->sda_pin, true);
		(void)wcam_od_scl_high(s->scl_pin);
		delay_for_interval(50, NSEC_PER_USEC);
		if (!wcam_od_read16(s->sda_pin, s->scl_pin, (uint8_t)t->slave, (uint16_t)t->id_reg, &id) ||
		    id != t->id) {
			say("rear[%u] %s: ID mismatch (got %#06x want %#06x)\n", slot, s->name, id, t->id);
			return false;
		}
	}
	if (slot == WCAM_REAR_SLOT_MAIN_LYT808) {
		wcam_wide_chip_id = id;
	} else if (slot == WCAM_REAR_SLOT_UW_IMX581) {
		wcam_uw_chip_id = id;
	} else if (slot == WCAM_REAR_SLOT_TELE_OV64B40) {
		wcam_tele_chip_id = id;
	}
	say("rear[%u] %s: ID %#06x OK via %s (CCI%u-M%u CSIPHY%u)\n",
	    slot, s->name, id, wcam_rear_cci ? "CCI" : "GPIO-OD", s->cci_idx, s->cci_master, s->csiphy_idx);

	if (!wcam_rear_tab_write(s, wcam_rear_cci, (uint8_t)t->slave, init, t->init_count, "init") ||
	    !wcam_rear_tab_write(s, wcam_rear_cci, (uint8_t)t->slave, mode, t->mode_count, "mode")) {
		return false;
	}
	/* Power up per-slot VCM (AK7316+DW9828 / AK7377 / SEM1217S); strictly fail-soft/non-fatal. */
	(void)wcam_rear_vcm_power_up_slot(slot, s);
	if (slot == WCAM_REAR_SLOT_MAIN_LYT808) {
		/* Read P24C256F calibration EEPROM once (non-fatal if absent/NACK). */
		wcam_rear_eeprom_load(s);
	}
	return true;
}

static bool
wcam_rear_end(const struct wcam_tab *t, const struct wcam_reg *off)
{
	uint8_t slot = wcam_rear_active_slot;
	if ((size_t)slot >= sizeof(wcam_rear_sensors) / sizeof(wcam_rear_sensors[0])) {
		slot = WCAM_REAR_SLOT_MAIN_LYT808;
	}
	const struct wcam_rear_sensor *s = &wcam_rear_sensors[slot];
	vm_offset_t phy = wcam_rear_phy_base(slot);
	bool ok = true;
	if (wcam_sensor_streaming) {
		bool stream_off_ok = (t != NULL && off != NULL) &&
		    wcam_rear_tab_write(s, wcam_rear_cci, (uint8_t)t->slave, off, t->off_count, "stream off");
		wcam_sensor_streaming = false;
		if (!stream_off_ok) {
			/* Stream-off CCI/I2C NACK: force sensor reset low + gate MCLK before CSID reset
			 * so MIPI C-PHY lanes go idle and teardown completes cleanly without HELD latch. */
			say("rear[%u] stream-off NACK: forcing reset low + MCLK off before CSID reset\n", slot);
			wcam_pin_reset(s->reset_pin, false);
			(void)wcam_mclk_set(s->mclk_rcg, s->mclk_cbcr, s->mclk_pin, false);
			ms(10);
		} else {
			ms(45);
		}
	}
	if (wcam_path_configured || wcam_submitted) {
		bool path_ok = wcam_csid_reset(true);
		wcam_wr(wcam_csid, WCAM_CSID_RX_CFG0, 0u);
		wcam_wr(wcam_csid, WCAM_CSID_RX_CFG1, 0u);
		wcam_wr(wcam_csid, WCAM_CSID_PATH_CFG0, 0u);
		wcam_wr(wcam_csid, WCAM_WM0_CFG, 0u);
		path_ok = wcam_pd_stop_and_drain(false) && path_ok;
		path_ok = wcam_poll(wcam_csid, WCAM_WM0_FIFO, UINT32_MAX, 0u, 100000u) && path_ok;
		if (!path_ok) {
			return false; /* retain mappings until ownership is recovered */
		}
		wcam_submitted = wcam_path_configured = false;
	}
	uint32_t fsr = 0;
	ok = wcam_smmu_release(&fsr) && !(fsr & WCAM_SMMU_FSR_FAULT) && ok;
	if (wcam_rear_pins) {
		wcam_rear_vcm_power_down();
		wcam_pin_reset(s->reset_pin, false);
		(void)wcam_mclk_set(s->mclk_rcg, s->mclk_cbcr, s->mclk_pin, false);
		while (wcam_rear_rails) {
			unsigned r = --wcam_rear_rails;
			ok = annibale_rpmh_regulator(s->rails[r].name, s->rails[r].mv, false, ANNIBALE_RPMH_MODE_NONE) && ok;
		}
		ms(5);
		wr(GPIO_CFG(s->sda_pin), wcam_rear_sda);
		wr(GPIO_CFG(s->scl_pin), wcam_rear_scl);
		wcam_rear_pins = false;
	}
	wcam_phy_down(phy);
	wcam_cpas_teardown();
	return wcam_clocks_down() && ok;
}

static void
wcam_rear_capture_selftest(void)
{
	const struct wcam_rear_sensor *s = &wcam_rear_sensors[0]; /* LYT-808 rear-main */
	const struct wcam_power *pwr = NULL;
	const struct wcam_reg *regs = NULL;
	const struct wcam_tab *t = wcam_tab_load_named("lyt808.tab", &pwr, &regs);
	if (!wcam_rear_supported(t)) {
		return;
	}
	wcam_rear_settle_override = 0u;
	uint32_t dma_bytes = wcam_calc_dma_bytes(t->width, t->height, &wcam_stride);
	if (dma_bytes == 0u || !wcam_buf_alloc(1u) || !wcam_map_pipeline()) {
		say("rear capture selftest: buffer/MMIO setup failed\n");
		return;
	}
	wcam_dma_bytes = dma_bytes;

	const struct wcam_reg *init = regs;
	const struct wcam_reg *mode = init + t->init_count;
	const struct wcam_reg *on = mode + t->mode_count;
	const struct wcam_reg *off = on + t->on_count;
	uint32_t target_frames = wcam_boot_frames;
	if (target_frames == 0u) {
		target_frames = 3u;
	} else if (target_frames > 16u) {
		target_frames = 16u;
	}

	say("rear capture selftest (LYT-808, CSIPHY1): %ux%u stride=%u dma=%u frames=%u\n",
	    t->width, t->height, wcam_stride, wcam_dma_bytes, target_frames);

	if (!wcam_rear_begin(t, init)) {
		goto cleanup;
	}
	bzero((void *)wcam_buf_vbase, wcam_dma_bytes);
	FlushPoC_DcacheRegion(wcam_buf_vbase, wcam_dma_bytes);

	/* CSIPHY1 -> phy_sel = 2 (csiphy_idx 1 + base_idx 1) */
	if (!wcam_csid_configure_phy(t, wcam_buf_pbase[0], 2u) || !wcam_smmu_configure()) {
		say("rear capture selftest: CSID/SMMU configure failed\n");
		goto cleanup;
	}
	wcam_pd_configure(t, 1u);

	wcam_submitted = true;
#ifdef KERNEL
	boolean_t istate = ml_set_interrupts_enabled(FALSE);
#endif
	wcam_wr(wcam_csid, WCAM_WM0_ADDR, (uint32_t)(wcam_buf_pbase[0] >> 8));
	wcam_wr(wcam_csid, WCAM_WM0_CFG, 1u);
	wcam_pd_arm_first();
	wcam_wr(wcam_csid, WCAM_CSID_RUP_AUP, wcam_pd_rup_aup());
	wcam_pd_resume();
	wcam_wr(wcam_csid, WCAM_CSID_PATH_CTRL, 1u);
#ifdef KERNEL
	ml_set_interrupts_enabled(istate);
#endif

	wcam_sensor_streaming = true;
	if (!wcam_rear_tab_write(s, wcam_rear_cci, (uint8_t)t->slave, on, t->on_count, "stream on")) {
		goto cleanup;
	}

	uint32_t ok_frames = 0;
	for (uint32_t f = 0; f < target_frames; f++) {
		struct wcam_wait_result res;
		wcam_wait_frame(wcam_buf_pbase[0], &res);
		if (res.error != 0) {
			say("rear frame %u/%u FAILED err=%d buf=%#x consumed=%#x(want %#x) top=%#x rx=%#x path=%#x\n",
			    f + 1u, target_frames, res.error, res.buf_irq, res.consumed_addr,
			    (uint32_t)(wcam_buf_pbase[0] >> 8), res.top_irq, res.rx_irq, res.path_irq);
			break;
		}
		wcam_pd_check_done(res.buf_irq, res.top_irq, 0u);
		wcam_pd_finish_slot(0u);
		FlushPoC_DcacheRegion(wcam_buf_vbase, wcam_dma_bytes);
		struct wcam_frame_stats st;
		wcam_compute_raw10_stats((const uint8_t *)wcam_buf_vbase, t->width, t->height, wcam_stride, &st);
		say("rear frame %u/%u OK buf=%#x consumed=%#x pd=%u nz=%u.%u%% mean=%u min=%u max=%u row_var=%u distinct=%u\n",
		    f + 1u, target_frames, res.buf_irq, res.consumed_addr,
		    (wcam_pd_ready_flags & ANNIBALE_CAM_PD_VALID) != 0u ? 1u : 0u,
		    st.nonzero_permille / 10u, st.nonzero_permille % 10u,
		    st.mean_px, st.min_px, st.max_px, st.row_var_mean, st.distinct_luma);
		ok_frames++;
		if (f + 1u < target_frames) {
			wcam_wr(wcam_csid, WCAM_CSID_BUF_CLEAR, wcam_pd_buf_clear_mask());
			wcam_wr(wcam_csid, WCAM_CSID_IRQ_CMD, 1u);
			wcam_wr(wcam_csid, WCAM_WM0_ADDR, (uint32_t)(wcam_buf_pbase[0] >> 8));
			wcam_pd_queue_next(0u);
			wcam_wr(wcam_csid, WCAM_CSID_RUP_AUP, wcam_pd_rup_aup());
		}
	}
	say("rear capture selftest summary: %u/%u frames captured cleanly\n", ok_frames, target_frames);
cleanup:
	if (!wcam_rear_end(t, off)) {
		wcam_reset_failed = true;
	}
}

/* ---- Optional /dev/annibale-camera bridge on waffle (gated by waffle_cam_dev=1) --------------------- */

static lck_grp_t *wcam_dev_lck_grp;
static lck_mtx_t *wcam_dev_lock;
static bool wcam_dev_registered;
static bool wcam_dev_open_flag;
static volatile bool wcam_return_stopping;
static const struct wcam_tab *wcam_dev_tab, *wcam_front_tab, *wcam_back_tab;
static const struct wcam_tab *wcam_uw_tab, *wcam_tele_tab;
static const struct wcam_reg *wcam_front_regs, *wcam_back_regs, *wcam_uw_regs, *wcam_tele_regs;
static const struct wcam_power *wcam_front_power, *wcam_back_power, *wcam_uw_power, *wcam_tele_power;
static const struct wcam_power *wcam_dev_pwr;
static const struct wcam_reg *wcam_dev_regs;
static uint32_t wcam_dev_rear_hw_mode; /* 0: baseline wcam_back_tab->mode (Mode 21); else active delta mode {21,2,3,4,26} */
static struct annibale_camera_capture wcam_dev_cap;
static uint32_t wcam_dev_writing, wcam_dev_ready;
static bool wcam_dev_dma_verified;
static uint32_t wcam_dev_exp_lines = WCAM_IMX615_FLL_MIN - WCAM_IMX615_MARGIN;
static uint32_t wcam_dev_gain = WCAM_IMX615_GAIN_UNITY * 4u;
static uint32_t wcam_dev_fll = WCAM_IMX615_FLL_MIN;
static uint32_t wcam_dev_applied_exp, wcam_dev_applied_gain, wcam_dev_applied_fll;
static uint32_t wcam_dev_shown[3][4]; /* [0]=written, [1]=focus-lag, [2]=exp/gain/fll-lag: {fll, exp, gain, focus} */
static bool wcam_dev_prof_active;
static uint32_t wcam_dev_prof_width, wcam_dev_prof_height, wcam_dev_prof_stride;
static uint32_t wcam_dev_prof_bayer = WCAM_IMX615_BAYER_RGGB;
static uint32_t wcam_dev_prof_sensor = 2u;

static uint32_t
wcam_dev_out_width(void)
{
	return wcam_dev_prof_active ? wcam_dev_prof_width :
	    (wcam_dev_tab != NULL ? wcam_dev_tab->width : 0u);
}

static uint32_t
wcam_dev_out_height(void)
{
	return wcam_dev_prof_active ? wcam_dev_prof_height :
	    (wcam_dev_tab != NULL ? wcam_dev_tab->height : 0u);
}

static uint32_t
wcam_dev_out_stride(void)
{
	return wcam_dev_prof_active ? wcam_dev_prof_stride : wcam_stride;
}

static uint32_t
wcam_dev_out_bayer(void)
{
	return wcam_dev_prof_active ? wcam_dev_prof_bayer : WCAM_IMX615_BAYER_RGGB;
}

static uint32_t
wcam_dev_out_sensor(void)
{
	return wcam_dev_prof_active ? wcam_dev_prof_sensor : 2u;
}

static bool
wcam_dev_held(void)
{
	return wcam_dev_cap.state == ANNIBALE_CAM_CAPTURE_RUNNING ||
	       wcam_dev_cap.state == ANNIBALE_CAM_CAPTURE_HELD;
}

static inline bool
wcam_rear_is_tab(const struct wcam_tab *t)
{
	return t != NULL && (t == wcam_back_tab || t == wcam_uw_tab || t == wcam_tele_tab);
}

/* Safe one-shot read-only ID verification for UW (IMX581) and Tele (OV64B40) on live boot
 * when fw/imx581.tab or fw/ov64b40.tab is staged without requiring boot-arg waffle_cam_rear=1. */
static void
wcam_probe_subcameras_once(void)
{
	if (wcam_subcam_probed_once || wcam_clocks_owned || wcam_rear_pins || wcam_sensor_powered) {
		return;
	}
	bool want_uw = (wcam_uw_tab != NULL && wcam_uw_chip_id == 0u);
	bool want_tele = (wcam_tele_tab != NULL && wcam_tele_chip_id == 0u);
	if (!want_uw && !want_tele) {
		wcam_subcam_probed_once = true;
		return;
	}
	wcam_subcam_probed_once = true;
	if (!annibale_rpmh_arc_vote("mmcx.lvl", ANNIBALE_RPMPD_LEVEL_NOM) ||
	    !annibale_rpmh_arc_vote("mxc.lvl", ANNIBALE_RPMPD_LEVEL_NOM)) {
		say("subcam probe: MMCX/MXC vote failed\n");
		return;
	}
	(void)wcam_cbcr_enable(gcc, GCC_CAMERA_AHB_CBCR, false);
	(void)wcam_cbcr_enable(gcc, GCC_CAMERA_XO_CBCR, true);
	(void)wcam_cbcr_enable(camcc, WCAM_CC_GDSC_CBCR, false);
	(void)wcam_rcg_write(camcc, WCAM_CC_XO_CMD, 1u, 2u);
	(void)wcam_rcg_write(camcc, WCAM_CC_SLOW_AHB_CMD, 1u, 2u);
	if (!gdsc_on()) {
		say("subcam probe: titan_top GDSC failed\n");
		return;
	}
	(void)wcam_cbcr_enable(camcc, WCAM_CC_CPAS_AHB_CBCR, true);
	(void)wcam_cbcr_enable(camcc, WCAM_CC_CORE_AHB_CBCR, true);
	bool cci0_clk = want_uw && wcam_rcg_write(camcc, WCAM_CC_CCI0_CMD, 1u, 2u) &&
	    wcam_cbcr_enable(camcc, WCAM_CC_CCI0_CBCR, true);
	bool cci1_clk = want_tele && wcam_rcg_write(camcc, WCAM_CC_CCI1_CMD, 1u, 2u) &&
	    wcam_cbcr_enable(camcc, WCAM_CC_CCI1_CBCR, true);
	if (want_uw && wcam_cci0 == 0) {
		wcam_cci0 = ml_io_map(WCAM_CCI0_PHYS, WCAM_CCI_SIZE);
	}
	if (want_tele && wcam_cci1 == 0) {
		wcam_cci1 = ml_io_map(WCAM_CCI1_PHYS, WCAM_CCI_SIZE);
	}
	const uint8_t slots[2] = { WCAM_REAR_SLOT_UW_IMX581, WCAM_REAR_SLOT_TELE_OV64B40 };
	for (size_t k = 0; k < 2u; k++) {
		uint8_t slot = slots[k];
		if ((slot == WCAM_REAR_SLOT_UW_IMX581 && !want_uw) ||
		    (slot == WCAM_REAR_SLOT_TELE_OV64B40 && !want_tele)) {
			continue;
		}
		const struct wcam_rear_sensor *s = &wcam_rear_sensors[slot];
		uint32_t saved_sda = rd(GPIO_CFG(s->sda_pin));
		uint32_t saved_scl = rd(GPIO_CFG(s->scl_pin));
		wcam_pin_reset(s->reset_pin, false);
		for (uint8_t r = 0; r < s->rail_count; r++) {
			(void)annibale_rpmh_regulator(s->rails[r].name, s->rails[r].mv,
			    true, ANNIBALE_RPMH_MODE_HPM);
			ms(1);
		}
		(void)wcam_mclk_set(s->mclk_rcg, s->mclk_cbcr, s->mclk_pin, true);
		ms(2);
		wcam_pin_reset(s->reset_pin, true);
		ms(10);

		uint16_t id = 0;
		bool got = false;
		const char *bus = "none";
		vm_offset_t cci_base = (s->cci_idx == 0u) ? wcam_cci0 : wcam_cci1;
		bool cci_ok = (s->cci_idx == 0u) ? cci0_clk : cci1_clk;
		if (cci_ok && cci_base != 0) {
			wr(GPIO_CFG(s->sda_pin), (1u << 2) | 3u);
			wr(GPIO_CFG(s->scl_pin), (1u << 2) | 3u);
			delay_for_interval(50, NSEC_PER_USEC);
			if (wcam_cci_init(cci_base, s->cci_master) &&
			    wcam_cci_read16(cci_base, s->cci_master, s->slave7, s->id_reg, &id)) {
				got = true;
				bus = "CCI";
			}
		}
		if (!got) {
			wcam_od_sda(s->sda_pin, true);
			(void)wcam_od_scl_high(s->scl_pin);
			delay_for_interval(50, NSEC_PER_USEC);
			if (wcam_od_read16(s->sda_pin, s->scl_pin, s->slave7, s->id_reg, &id)) {
				got = true;
				bus = "GPIO-OD";
			}
		}
		if (got && id == s->expected_id) {
			if (slot == WCAM_REAR_SLOT_UW_IMX581) {
				wcam_uw_chip_id = id;
			} else {
				wcam_tele_chip_id = id;
			}
		}
		say("subcam[%u] %s: bus=%s id=%#06x want=%#06x (%s)\n",
		    slot, s->name, bus, id, s->expected_id,
		    (got && id == s->expected_id) ? "READY" : "SKIP");

		wcam_pin_reset(s->reset_pin, false);
		(void)wcam_mclk_set(s->mclk_rcg, s->mclk_cbcr, s->mclk_pin, false);
		for (int r = (int)s->rail_count - 1; r >= 0; r--) {
			(void)annibale_rpmh_regulator(s->rails[r].name, s->rails[r].mv,
			    false, ANNIBALE_RPMH_MODE_NONE);
		}
		wr(GPIO_CFG(s->sda_pin), saved_sda);
		wr(GPIO_CFG(s->scl_pin), saved_scl);
		ms(5);
	}
}

static int
wcam_dev_open(dev_t dev __unused, int flags __unused, int devtype __unused, struct proc *p __unused)
{
	lck_mtx_lock(wcam_dev_lock);
	if (__atomic_load_n(&wcam_boot_busy, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&wcam_return_stopping, __ATOMIC_ACQUIRE) ||
	    wcam_reset_failed || wcam_dev_open_flag || wcam_dev_held()) {
		lck_mtx_unlock(wcam_dev_lock);
		return EBUSY;
	}
	wcam_front_tab = tab_load(&wcam_front_power, &wcam_front_regs);
	wcam_dev_tab = wcam_front_tab;
	wcam_dev_pwr = wcam_front_power;
	wcam_dev_regs = wcam_front_regs;
	if (wcam_dev_tab == NULL) {
		lck_mtx_unlock(wcam_dev_lock);
		return ENXIO;
	}
	uint32_t dma_bytes = wcam_calc_dma_bytes(wcam_dev_tab->width, wcam_dev_tab->height, &wcam_stride);
	if (dma_bytes == 0u || !wcam_buf_alloc(2u) || !wcam_map_pipeline()) {
		lck_mtx_unlock(wcam_dev_lock);
		return EIO;
	}
	wcam_dma_bytes = dma_bytes;
	wcam_back_tab = wcam_tab_load_named("lyt808.tab", &wcam_back_power, &wcam_back_regs);
	if (!wcam_rear_supported(wcam_back_tab) || wcam_phy1 == 0) {
		wcam_back_tab = NULL;
	}
	wcam_uw_tab = wcam_tab_load_named_opt("imx581.tab", &wcam_uw_power, &wcam_uw_regs, true);
	if (wcam_rear_slot_for_tab(wcam_uw_tab) != (int)WCAM_REAR_SLOT_UW_IMX581 || !wcam_rear_supported(wcam_uw_tab) || wcam_phy2 == 0) {
		wcam_uw_tab = NULL;
	}
	wcam_tele_tab = wcam_tab_load_named_opt("ov64b40.tab", &wcam_tele_power, &wcam_tele_regs, true);
	if (wcam_rear_slot_for_tab(wcam_tele_tab) != (int)WCAM_REAR_SLOT_TELE_OV64B40 || !wcam_rear_supported(wcam_tele_tab) || wcam_phy0 == 0) {
		wcam_tele_tab = NULL;
	}
	wcam_probe_subcameras_once();
	wcam_dev_open_flag = true;
	__atomic_store_n(&wcam_dev_abort, false, __ATOMIC_RELEASE);
	wcam_dev_dma_verified = false;
	wcam_dev_prof_active = false;
	wcam_dev_rear_hw_mode = 0u;
	wcam_rear_settle_override = 0u;
	wcam_pd_ready_flags = 0u;
	wcam_pd_frame_flags = 0u;
	wcam_dev_prof_width = wcam_dev_tab->width;
	wcam_dev_prof_height = wcam_dev_tab->height;
	wcam_dev_prof_stride = wcam_stride;
	wcam_dev_prof_bayer = WCAM_IMX615_BAYER_RGGB;
	wcam_dev_prof_sensor = 2u;
	bzero(&wcam_dev_cap, sizeof(wcam_dev_cap));
	wcam_dev_cap.state = ANNIBALE_CAM_CAPTURE_READY;
	wcam_dev_cap.width = wcam_dev_tab->width;
	wcam_dev_cap.height = wcam_dev_tab->height;
	wcam_dev_cap.stride = wcam_stride;
	wcam_dev_cap.bytes = wcam_stride * wcam_dev_tab->height;
	wcam_dev_fll = wcam_dev_tab->frame_length >= WCAM_IMX615_FLL_MIN ?
	    wcam_dev_tab->frame_length : WCAM_IMX615_FLL_MIN;
	wcam_dev_exp_lines = wcam_dev_fll - WCAM_IMX615_MARGIN;
	wcam_dev_gain = WCAM_IMX615_GAIN_UNITY * 4u;
	wcam_dev_applied_exp = wcam_dev_applied_gain = wcam_dev_applied_fll = 0;
	say("dev open: IMX615 %ux%u stride=%u ready (uw=%#x tele=%#x)\n",
	    wcam_dev_tab->width, wcam_dev_tab->height, wcam_stride, wcam_uw_chip_id, wcam_tele_chip_id);
	lck_mtx_unlock(wcam_dev_lock);
	return 0;
}

static bool
wcam_dev_stop(const struct wcam_tab *t, const struct wcam_reg *off, bool fifo)
{
	return wcam_rear_is_tab(t) ? wcam_rear_end(t, off) : wcam_pipeline_stop(t, off, fifo);
}

/* Software metadata is not proof of sensor state after an incomplete
 * exposure update or a stopped/restarted capture. Keep requested controls. */
static void
wcam_dev_invalidate_exposure(void)
{
	wcam_dev_applied_fll = wcam_dev_applied_exp = wcam_dev_applied_gain = 0u;
	bzero(wcam_dev_shown, sizeof(wcam_dev_shown));
}

/* A partly applied exposure cannot label a frame with trusted old values.
 * Use the normal camera stop contract and retain HELD on stop failure. */
static void
wcam_dev_exposure_failed_locked(const struct wcam_tab *t, const struct wcam_reg *off)
{
	wcam_dev_dma_verified = false;
	wcam_dev_cap.flags = 0u;
	wcam_dev_cap.error = EIO;
	wcam_dev_invalidate_exposure();
	wcam_dev_cap.state = wcam_dev_stop(t, off, true) ?
	    ANNIBALE_CAM_CAPTURE_FAILED : ANNIBALE_CAM_CAPTURE_HELD;
	wcam_pd_ready_flags = 0u;
	wcam_pd_frame_flags = 0u;
}

/* Build an effective wcam_tab reflecting any active LYT-808 same-link delta mode (2/3/4/26/21). */
static void
wcam_dev_effective_tab(const struct wcam_tab *base, struct wcam_tab *out)
{
	*out = *base;
	if (base == wcam_back_tab && base->output_pixel_clock == 1373620000u && wcam_dev_rear_hw_mode != 0u) {
		const struct wcam_lyt808_mode_spec *mspec = wcam_rear_lyt808_mode_spec(wcam_dev_rear_hw_mode);
		if (mspec != NULL) {
			out->mode = mspec->mode;
			out->width = mspec->width;
			out->height = mspec->height;
			out->fps_milli = mspec->fps_milli;
			out->frame_length = mspec->frame_length;
		}
	}
}

static bool wcam_dev_expose(const struct wcam_tab *t);

/*
 * Fast in-kernel LYT-808 register-delta switch on the identical 2003.2 Msps C-PHY link
 * (Modes 21 <-> 2 <-> 3 <-> 4/26). Same-height switches (30fps <-> 60fps) apply inside
 * 0x0104 group-hold with zero stream interruption; 4:3 <-> 16:9 height switches pause
 * stream_on, reset CSID/WM0/WM1, apply the 4- or 6-register delta, and resume in ~35 ms
 * without powering down the sensor or re-writing the 685-register init table.
 */
static int
wcam_rear_switch_mode_locked(uint32_t target_mode)
{
	const struct wcam_tab *base = wcam_dev_tab;
	if (wcam_dev_prof_sensor != 1u || base == NULL || base != wcam_back_tab ||
	    base->output_pixel_clock != 1373620000u) {
		return ENOTSUP;
	}
	if (target_mode == ~0u || target_mode == 0u || target_mode == 24u) {
		target_mode = base->mode;
	}
	uint32_t cur_mode = wcam_dev_rear_hw_mode != 0u ? wcam_dev_rear_hw_mode : base->mode;
	const struct wcam_lyt808_mode_spec *from = wcam_rear_lyt808_mode_spec(cur_mode);
	const struct wcam_lyt808_mode_spec *to = wcam_rear_lyt808_mode_spec(target_mode);
	if (from == NULL || to == NULL) {
		return ENOTSUP;
	}
	if (from->mode == to->mode) {
		return 0;
	}
	uint32_t new_stride = 0u;
	uint32_t new_dma = wcam_calc_dma_bytes(to->width, to->height, &new_stride);
	if (new_dma == 0u) {
		return EINVAL;
	}
	uint32_t new_fll = to->frame_length;
	uint32_t max_exp = new_fll > WCAM_IMX615_MARGIN ? new_fll - WCAM_IMX615_MARGIN : 4u;
	uint32_t new_exp = wcam_dev_exp_lines > max_exp ? max_exp : wcam_dev_exp_lines;
	if (new_exp < 4u) {
		new_exp = 4u;
	}

	if (wcam_dev_cap.state != ANNIBALE_CAM_CAPTURE_STREAMING) {
		/* A stopped capture can still expose its last frame. Do not
		 * describe those old pixels with the newly queued mode. */
		wcam_dev_dma_verified = false;
		wcam_dev_cap.flags = 0u;
		wcam_pd_ready_flags = wcam_pd_frame_flags = 0u;
		wcam_dev_invalidate_exposure();
		wcam_dev_rear_hw_mode = to->mode;
		wcam_stride = new_stride;
		wcam_dma_bytes = new_dma;
		wcam_dev_prof_width = to->width;
		wcam_dev_prof_height = to->height;
		wcam_dev_prof_stride = new_stride;
		wcam_dev_cap.width = to->width;
		wcam_dev_cap.height = to->height;
		wcam_dev_cap.stride = new_stride;
		wcam_dev_cap.bytes = new_stride * to->height;
		wcam_dev_fll = new_fll;
		wcam_dev_exp_lines = new_exp;
		say("rear: queued LYT-808 delta mode %u (%ux%u @ %u fps)\n",
		    to->mode, to->width, to->height, to->fps_milli / 1000u);
		return 0;
	}

	const struct wcam_rear_sensor *s = &wcam_rear_sensors[WCAM_REAR_SLOT_MAIN_LYT808];
	uint8_t slave = (uint8_t)base->slave;
	const struct wcam_reg *init = wcam_dev_regs;
	const struct wcam_reg *mode = init + base->init_count;
	const struct wcam_reg *on = mode + base->mode_count;
	const struct wcam_reg *off = on + base->on_count;
	/* Same-geometry 30fps <-> 60fps switch (Mode 21 <-> Mode 2 or Mode 3 <-> Mode 4/26): 2-reg group-hold! */
	if (from->width == to->width && from->height == to->height) {
		if (!wcam_rear_lyt808_write_delta(s, slave, from, to, true, new_exp)) {
			say("rear: LYT-808 live FPS delta %u->%u failed\n", from->mode, to->mode);
			goto switch_fail;
		}
		wcam_dev_rear_hw_mode = to->mode;
		wcam_dev_fll = new_fll;
		wcam_dev_exp_lines = new_exp;
		wcam_dev_applied_fll = new_fll;
		wcam_dev_applied_exp = new_exp;
		/* Geometry matches, but the previous completed frame belongs
		 * to the old timing mode. A fresh completion republishes it. */
		wcam_dev_dma_verified = false;
		wcam_dev_cap.flags = 0u;
		wcam_pd_ready_flags = 0u;
		say("rear: LYT-808 live delta %u->%u (%ux%u @ %u fps, 2 regs group-hold)\n",
		    from->mode, to->mode, to->width, to->height, to->fps_milli / 1000u);
		return 0;
	}

	/* Height-changing switch (4:3 3072 <-> 16:9 2304) on identical 2003.2 Msps C-PHY link. */

	if (wcam_sensor_streaming) {
		if (!wcam_rear_tab_write(s, wcam_rear_cci, slave, off, base->off_count, "mode-switch off")) {
			goto switch_fail;
		}
		wcam_sensor_streaming = false;
		ms(35);
	}
	if (!wcam_csid_reset(true)) {
		goto switch_fail;
	}
	wcam_wr(wcam_csid, WCAM_CSID_RX_CFG0, 0u);
	wcam_wr(wcam_csid, WCAM_CSID_PATH_CFG0, 0u);
	wcam_wr(wcam_csid, WCAM_WM0_CFG, 0u);
	if (!wcam_pd_stop_and_drain(false) ||
	    !wcam_poll(wcam_csid, WCAM_WM0_FIFO, UINT32_MAX, 0u, 100000u)) {
		goto switch_fail;
	}
	wcam_submitted = false;
	wcam_path_configured = false;

	if (!wcam_rear_lyt808_write_delta(s, slave, from, to, false, 0u)) {
		goto switch_fail;
	}
	wcam_dev_rear_hw_mode = to->mode;
	wcam_stride = new_stride;
	wcam_dma_bytes = new_dma;
	wcam_dev_prof_width = to->width;
	wcam_dev_prof_height = to->height;
	wcam_dev_prof_stride = new_stride;
	wcam_dev_cap.width = to->width;
	wcam_dev_cap.height = to->height;
	wcam_dev_cap.stride = new_stride;
	wcam_dev_cap.bytes = new_stride * to->height;
	wcam_dev_cap.flags = 0u;
	wcam_dev_dma_verified = false;
	wcam_dev_fll = new_fll;
	wcam_dev_exp_lines = new_exp;
	wcam_dev_invalidate_exposure();

	struct wcam_tab eff;
	wcam_dev_effective_tab(base, &eff);
	for (uint32_t sl = 0; sl < 2u; sl++) {
		vm_offset_t va = wcam_buf_vbase + (vm_offset_t)sl * WCAM_SLOT_SIZE;
		bzero((void *)va, wcam_dma_bytes);
		FlushPoC_DcacheRegion(va, wcam_dma_bytes);
	}
	if (!wcam_csid_configure_phy(&eff, wcam_buf_pbase[0], 2u)) {
		goto switch_fail;
	}
	wcam_pd_configure(&eff, 2u);

	wcam_submitted = true;
	wcam_dev_writing = 0u;
#ifdef KERNEL
	boolean_t istate = ml_set_interrupts_enabled(FALSE);
#endif
	wcam_wr(wcam_csid, WCAM_WM0_ADDR, (uint32_t)(wcam_buf_pbase[0] >> 8));
	wcam_wr(wcam_csid, WCAM_WM0_CFG, 1u);
	wcam_pd_arm_first();
	wcam_wr(wcam_csid, WCAM_CSID_RUP_AUP, wcam_pd_rup_aup());
	wcam_pd_resume();
	wcam_wr(wcam_csid, WCAM_CSID_PATH_CTRL, 1u);
#ifdef KERNEL
	ml_set_interrupts_enabled(istate);
#endif

	if (!wcam_dev_expose(base)) {
		goto switch_fail;
	}
	wcam_dev_applied_fll = wcam_dev_fll;
	wcam_dev_applied_exp = wcam_dev_exp_lines;
	wcam_dev_applied_gain = wcam_dev_gain;
	uint32_t cur_focus = wcam_rear_vcm_active ? wcam_rear_vcm_pos : ANNIBALE_CAMERA_NO_FOCUS;
	for (int sl = 0; sl < 3; sl++) {
		wcam_dev_shown[sl][0] = wcam_dev_applied_fll;
		wcam_dev_shown[sl][1] = wcam_dev_applied_exp;
		wcam_dev_shown[sl][2] = wcam_dev_applied_gain;
		wcam_dev_shown[sl][3] = cur_focus;
	}
	wcam_sensor_streaming = true;
	if (!wcam_rear_tab_write(s, wcam_rear_cci, slave, on, base->on_count, "mode-switch on")) {
		goto switch_fail;
	}
	say("rear: LYT-808 fast delta %u->%u (%ux%u @ %u fps, PD %ux%u)\n",
	    from->mode, to->mode, to->width, to->height, to->fps_milli / 1000u,
	    to->pd_width, to->pd_height);
	return 0;

switch_fail:
	wcam_dev_exposure_failed_locked(base, off);
	say("rear: LYT-808 fast delta %u->%u failed (state=%u)\n", from->mode, to->mode, wcam_dev_cap.state);
	return EIO;
}

/* Per-sensor exposure & analog gain over the active camera's own control bus. */
static bool
wcam_dev_expose(const struct wcam_tab *t)
{
	if (!wcam_rear_is_tab(t)) {
		return wcam_imx615_apply_exposure((uint8_t)t->slave, wcam_dev_fll, wcam_dev_exp_lines, wcam_dev_gain);
	}
	int slot_i = wcam_rear_slot_for_tab(t);
	if (slot_i < 0 || (size_t)slot_i >= sizeof(wcam_rear_sensors) / sizeof(wcam_rear_sensors[0])) {
		return false;
	}
	const struct wcam_rear_sensor *s = &wcam_rear_sensors[slot_i];
	uint8_t slave = (uint8_t)t->slave;
	uint32_t fll = wcam_dev_fll;
	uint32_t exp = wcam_dev_exp_lines;
	bool chg_fll = (wcam_dev_applied_fll != fll);
	bool chg_exp = (wcam_dev_applied_exp != exp);
	bool chg_gain = (wcam_dev_applied_gain != wcam_dev_gain);
	if (!chg_fll && !chg_exp && !chg_gain) {
		return true;
	}

	if (slot_i == (int)WCAM_REAR_SLOT_TELE_OV64B40) {
		/* OmniVision OV64B40 (com.qti.sensor.ov64b40_tele.so): even FLL/CIT, 24-bit BE, linear Q8 gain. */
		fll &= ~1u;
		exp &= ~1u;
		if (exp < 4u) {
			exp = 4u;
		}
		uint16_t gain_reg = wcam_ov64b40_gain_reg(wcam_dev_gain);
		if (!wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x3208u, 0x00u, 1u)) {
			return false;
		}
		bool ok = true;
		if (chg_fll) {
			ok = wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x3840u, (uint8_t)((fll >> 16) & 0xffu), 1u) &&
			    wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x380eu, (uint8_t)((fll >> 8) & 0xffu), 1u) &&
			    wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x380fu, (uint8_t)(fll & 0xffu), 1u);
		}
		if (ok && chg_exp) {
			ok = wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x3500u, (uint8_t)((exp >> 16) & 0xffu), 1u) &&
			    wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x3501u, (uint8_t)((exp >> 8) & 0xffu), 1u) &&
			    wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x3502u, (uint8_t)(exp & 0xffu), 1u);
		}
		if (ok && chg_gain) {
			ok = wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x3508u, (uint8_t)((gain_reg >> 8) & 0x0fu), 1u) &&
			    wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x3509u, (uint8_t)(gain_reg & 0xffu), 1u);
		}
		bool end_ok = wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x3208u, 0x10u, 1u);
		bool launch_ok = end_ok && wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x3208u, 0xa0u, 1u);
		return launch_ok && ok;
	}

	/* Sony LYT-808 (slot 0, 14-bit gain) and Sony IMX581 (slot 1, 10-bit gain + 0x3100 shift=0). */
	uint16_t gain_reg = (slot_i == (int)WCAM_REAR_SLOT_UW_IMX581) ?
	    wcam_imx581_gain_reg(wcam_dev_gain) : wcam_lyt808_gain_reg(wcam_dev_gain);
	if (!wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x0104, 1, 1)) {
		return false;
	}
	bool ok = true;
	if (slot_i == (int)WCAM_REAR_SLOT_UW_IMX581 && (chg_fll || chg_exp)) {
		ok = wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x3100u, 0u, 1u);
	}
	if (ok && chg_fll) {
		ok = wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x0340, (uint8_t)(fll >> 8), 1) &&
		     wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x0341, (uint8_t)fll, 1);
	}
	if (ok && chg_exp) {
		ok = wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x0202, (uint8_t)(exp >> 8), 1) &&
		     wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x0203, (uint8_t)exp, 1);
	}
	if (ok && chg_gain) {
		ok = wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x0204, (uint8_t)((gain_reg >> 8) & 0x3fu), 1) &&
		     wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x0205, (uint8_t)gain_reg, 1);
	}
	return wcam_rear_reg_write(s, wcam_rear_cci, slave, 0x0104, 0, 1) && ok;
}

static int
wcam_dev_close(dev_t dev __unused, int flags __unused, int devtype __unused, struct proc *p __unused)
{
	/* Signal any in-flight wcam_wait_frame() to abort within <=50ms before waiting on wcam_dev_lock. */
	__atomic_store_n(&wcam_dev_abort, true, __ATOMIC_RELEASE);
	lck_mtx_lock(wcam_dev_lock);
	if (wcam_dev_open_flag) {
		wcam_dev_open_flag = false;
		wcam_dev_prof_active = false;
		wcam_dev_rear_hw_mode = 0u;
		wcam_rear_settle_override = 0u;
		wcam_pd_ready_flags = 0u;
		wcam_pd_frame_flags = 0u;
		if (!wcam_dev_held()) {
			const struct wcam_reg *off = (wcam_dev_tab != NULL && wcam_dev_regs != NULL) ?
			    (wcam_dev_regs + wcam_dev_tab->init_count + wcam_dev_tab->mode_count +
			    wcam_dev_tab->on_count) : NULL;
			if (wcam_dev_cap.state == ANNIBALE_CAM_CAPTURE_STREAMING &&
			    !wcam_dev_stop(wcam_dev_tab, off, true)) {
				wcam_dev_cap.state = ANNIBALE_CAM_CAPTURE_HELD;
				wcam_dev_cap.error = EIO;
			} else {
				bzero(&wcam_dev_cap, sizeof(wcam_dev_cap));
				wcam_dev_dma_verified = false;
			}
		}
	}
	if (!__atomic_load_n(&wcam_return_stopping, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&wcam_dev_abort, false, __ATOMIC_RELEASE);
	}
	lck_mtx_unlock(wcam_dev_lock);
	return 0;
}

static void
wcam_dev_capture_locked(void)
{
	if (wcam_dev_held()) {
		return;
	}
	if (__atomic_load_n(&wcam_dev_abort, __ATOMIC_ACQUIRE)) {
		wcam_dev_cap.error = EINTR;
		return;
	}
	if (!wcam_dev_open_flag || !wcam_dev_prof_active || wcam_dev_tab == NULL || wcam_dev_regs == NULL) {
		wcam_dev_cap.state = ANNIBALE_CAM_CAPTURE_NO_PROFILE;
		wcam_dev_cap.error = ENXIO;
		return;
	}
	const struct wcam_tab *t = wcam_dev_tab;
	const struct wcam_reg *init = wcam_dev_regs;
	const struct wcam_reg *mode = init + t->init_count;
	const struct wcam_reg *on = mode + t->mode_count;
	const struct wcam_reg *off = on + t->on_count;
	bool rear = wcam_rear_is_tab(t);
	bool has_pd = (t == wcam_back_tab);

	if (wcam_dev_cap.state == ANNIBALE_CAM_CAPTURE_STREAMING) {
		if (wcam_dev_applied_exp != wcam_dev_exp_lines ||
		    wcam_dev_applied_gain != wcam_dev_gain ||
		    wcam_dev_applied_fll != wcam_dev_fll) {
			if (!wcam_dev_expose(t)) {
				wcam_dev_exposure_failed_locked(t, off);
				return;
			}
			wcam_dev_applied_fll = wcam_dev_fll;
			wcam_dev_applied_exp = wcam_dev_exp_lines;
			wcam_dev_applied_gain = wcam_dev_gain;
		}
		for (int s = 2; s > 0; s--) {
			for (int k = 0; k < 4; k++) {
				wcam_dev_shown[s][k] = wcam_dev_shown[s - 1][k];
			}
		}
		wcam_dev_shown[0][0] = wcam_dev_applied_fll;
		wcam_dev_shown[0][1] = wcam_dev_applied_exp;
		wcam_dev_shown[0][2] = wcam_dev_applied_gain;
		wcam_dev_shown[0][3] = (rear && wcam_rear_vcm_active) ?
		    wcam_rear_vcm_pos : ANNIBALE_CAMERA_NO_FOCUS;
		struct wcam_wait_result res;
		wcam_wait_frame(wcam_buf_pbase[wcam_dev_writing], &res);
		wcam_dev_cap.buf_done = res.buf_irq;
		wcam_dev_cap.top_irq = res.top_irq;
		wcam_dev_cap.rx_irq = res.rx_irq;
		wcam_dev_cap.path_irq = res.path_irq;
		wcam_dev_cap.consumed_addr = res.consumed_addr;
		if (res.error == 0) {
			uint32_t finished = wcam_dev_writing;
			if (has_pd) {
				wcam_pd_check_done(res.buf_irq, res.top_irq, finished);
			}
			wcam_dev_writing = finished ^ 1u;
			wcam_wr(wcam_csid, WCAM_CSID_BUF_CLEAR, wcam_pd_buf_clear_mask());
			wcam_wr(wcam_csid, WCAM_CSID_IRQ_CMD, 1u);
			wcam_wr(wcam_csid, WCAM_WM0_ADDR, (uint32_t)(wcam_buf_pbase[wcam_dev_writing] >> 8));
			if (has_pd) {
				wcam_pd_queue_next(wcam_dev_writing);
			}
			wcam_wr(wcam_csid, WCAM_CSID_RUP_AUP, wcam_pd_rup_aup());
			/* Apply pending VCM target at frame boundary / VBI; wcam_dev_shown[0][3] records it on the
			 * next capture so frame.focus tracks 2-frame lag (stationary post-settle exposure). */
			if (rear) {
				(void)wcam_rear_vcm_apply_pending();
			}
			if (has_pd) {
				wcam_pd_finish_slot(finished);
			}
			FlushPoC_DcacheRegion(wcam_buf_vbase + (vm_offset_t)finished * WCAM_SLOT_SIZE, wcam_dma_bytes);
			wcam_dev_ready = finished;
			wcam_dev_cap.dma_address = wcam_buf_pbase[finished];
			wcam_dev_cap.flags = ANNIBALE_CAM_CAPTURE_BUF_DONE | ANNIBALE_CAM_CAPTURE_ADDR_MATCH;
			wcam_dev_cap.time = res.time;
			wcam_dev_cap.sequence++;
			wcam_dev_cap.error = 0;
			wcam_dev_dma_verified = true;
			return;
		}
		wcam_dev_dma_verified = false;
		wcam_dev_cap.error = (uint32_t)res.error;
		wcam_dev_cap.state = wcam_dev_stop(t, off, true) ?
		    ANNIBALE_CAM_CAPTURE_FAILED : ANNIBALE_CAM_CAPTURE_HELD;
		return;
	}

	uint64_t seq = wcam_dev_cap.sequence;
	uint32_t out_w = wcam_dev_out_width();
	uint32_t out_h = wcam_dev_out_height();
	uint32_t out_s = wcam_dev_out_stride();
	bzero(&wcam_dev_cap, sizeof(wcam_dev_cap));
	wcam_dev_cap.state = ANNIBALE_CAM_CAPTURE_RUNNING;
	wcam_dev_cap.width = out_w;
	wcam_dev_cap.height = out_h;
	wcam_dev_cap.stride = out_s;
	wcam_dev_cap.bytes = out_s * out_h;
	wcam_dev_cap.sequence = seq;
	wcam_dev_dma_verified = false;
	/* A sensor startup can reset registers even if the control target is
	 * unchanged. Re-apply them and rebuild the frame-lag history. */
	wcam_dev_invalidate_exposure();

	int err = 0;
	int rear_slot_i = rear ? wcam_rear_slot_for_tab(t) : -1;
	uint8_t rear_slot = (rear_slot_i >= 0) ? (uint8_t)rear_slot_i : WCAM_REAR_SLOT_MAIN_LYT808;
	struct wcam_tab eff;
	wcam_dev_effective_tab(t, &eff);
	if (rear) {
		if (!wcam_rear_begin(t, init)) {
			err = EIO;
		} else if (has_pd && eff.mode != t->mode) {
			const struct wcam_lyt808_mode_spec *from_sp = wcam_rear_lyt808_mode_spec(t->mode);
			const struct wcam_lyt808_mode_spec *to_sp = wcam_rear_lyt808_mode_spec(eff.mode);
			if (from_sp == NULL || to_sp == NULL ||
			    !wcam_rear_lyt808_write_delta(&wcam_rear_sensors[0], (uint8_t)t->slave,
			    from_sp, to_sp, false, 0u)) {
				err = EIO;
			}
		}
	} else if (!wcam_clocks_up_for(true) || !wcam_cpas_setup() || !wcam_phy4_up(wcam_boot_settle)) {
		err = EIO;
	}
	if (!rear && err == 0) {
		wcam_sensor_powered = true;
		if (!tab_power_up(wcam_dev_pwr, t->pwrup_count)) {
			err = EIO;
		} else {
			(void)i2c_recover();
			uint16_t id = 0;
			if (!sensor_read16((uint8_t)t->slave, (uint16_t)t->id_reg, &id) || id != t->id) {
				err = ENXIO;
			} else {
				wcam_front_chip_id = id;
				if (!tab_write(t, init, t->init_count, "init") ||
				    !tab_write(t, mode, t->mode_count, "mode")) {
					err = EIO;
				}
			}
		}
	}
	if (err == 0) {
		for (uint32_t s = 0; s < 2u; s++) {
			vm_offset_t va = wcam_buf_vbase + (vm_offset_t)s * WCAM_SLOT_SIZE;
			bzero((void *)va, wcam_dma_bytes);
			FlushPoC_DcacheRegion(va, wcam_dma_bytes);
		}
		uint32_t phy_sel = rear ? wcam_rear_phy_sel(rear_slot) : 5u;
		if (!wcam_csid_configure_phy(&eff, wcam_buf_pbase[0], phy_sel) || !wcam_smmu_configure()) {
			err = EIO;
		} else if (has_pd) {
			wcam_pd_configure(&eff, 2u);
		}
	}
	if (err != 0) {
		wcam_dev_cap.error = (uint32_t)err;
		wcam_dev_cap.state = wcam_dev_stop(t, off, true) ?
		    ANNIBALE_CAM_CAPTURE_FAILED : ANNIBALE_CAM_CAPTURE_HELD;
		return;
	}

	wcam_submitted = true;
	wcam_dev_writing = 0u;
#ifdef KERNEL
	boolean_t istate = ml_set_interrupts_enabled(FALSE);
#endif
	wcam_wr(wcam_csid, WCAM_WM0_ADDR, (uint32_t)(wcam_buf_pbase[0] >> 8));
	wcam_wr(wcam_csid, WCAM_WM0_CFG, 1u);
	if (has_pd) {
		wcam_pd_arm_first();
	}
	wcam_wr(wcam_csid, WCAM_CSID_RUP_AUP, wcam_pd_rup_aup());
	if (has_pd) {
		wcam_pd_resume();
	}
	wcam_wr(wcam_csid, WCAM_CSID_PATH_CTRL, 1u);
#ifdef KERNEL
	ml_set_interrupts_enabled(istate);
#endif

	if (!wcam_dev_expose(t)) {
		wcam_dev_exposure_failed_locked(t, off);
		return;
	}
	wcam_dev_applied_fll = wcam_dev_fll;
	wcam_dev_applied_exp = wcam_dev_exp_lines;
	wcam_dev_applied_gain = wcam_dev_gain;
	uint32_t init_focus = (rear && wcam_rear_vcm_active) ? wcam_rear_vcm_pos : ANNIBALE_CAMERA_NO_FOCUS;
	for (int s = 0; s < 3; s++) {
		wcam_dev_shown[s][0] = wcam_dev_applied_fll;
		wcam_dev_shown[s][1] = wcam_dev_applied_exp;
		wcam_dev_shown[s][2] = wcam_dev_applied_gain;
		wcam_dev_shown[s][3] = init_focus;
	}

	wcam_sensor_streaming = true;
	struct wcam_wait_result res;
	bzero(&res, sizeof(res));
	bool started = rear ? wcam_rear_tab_write(&wcam_rear_sensors[rear_slot], wcam_rear_cci,
	    (uint8_t)t->slave, on, t->on_count, "stream on") : tab_write(t, on, t->on_count, "stream on");
	if (!started) {
		res.error = EIO;
	} else {
		wcam_wait_frame(wcam_buf_pbase[0], &res);
		if (res.error == 0 && has_pd) {
			wcam_pd_check_done(res.buf_irq, res.top_irq, 0u);
		}
	}
	wcam_dev_cap.buf_done = res.buf_irq;
	wcam_dev_cap.top_irq = res.top_irq;
	wcam_dev_cap.rx_irq = res.rx_irq;
	wcam_dev_cap.path_irq = res.path_irq;
	wcam_dev_cap.consumed_addr = res.consumed_addr;
	wcam_dev_cap.time = res.time;

	if (res.error == 0 && wcam_boot_keep_stream != 0u) {
		wcam_dev_writing = 1u;
		wcam_wr(wcam_csid, WCAM_CSID_BUF_CLEAR, wcam_pd_buf_clear_mask());
		wcam_wr(wcam_csid, WCAM_CSID_IRQ_CMD, 1u);
		wcam_wr(wcam_csid, WCAM_WM0_ADDR, (uint32_t)(wcam_buf_pbase[1] >> 8));
		if (has_pd) {
			wcam_pd_queue_next(1u);
		}
		wcam_wr(wcam_csid, WCAM_CSID_RUP_AUP, wcam_pd_rup_aup());
		if (rear) {
			(void)wcam_rear_vcm_apply_pending();
		}
		if (has_pd) {
			wcam_pd_finish_slot(0u);
		}
		FlushPoC_DcacheRegion(wcam_buf_vbase, wcam_dma_bytes);
		wcam_dev_ready = 0u;
		wcam_dev_cap.dma_address = wcam_buf_pbase[0];
		wcam_dev_cap.flags = ANNIBALE_CAM_CAPTURE_BUF_DONE | ANNIBALE_CAM_CAPTURE_ADDR_MATCH;
		wcam_dev_cap.state = ANNIBALE_CAM_CAPTURE_STREAMING;
		wcam_dev_cap.sequence = seq + 1u;
		wcam_dev_dma_verified = true;
		return;
	}

	uint32_t single_pd_flags = (res.error == 0 && has_pd) ? wcam_pd_frame_flags : 0u;
	bool stopped = wcam_dev_stop(t, off, true);
	FlushPoC_DcacheRegion(wcam_buf_vbase, wcam_dma_bytes);
	if (has_pd && wcam_pd_vbase != 0 && wcam_pd_dma_bytes != 0u) {
		FlushPoC_DcacheRegion(wcam_pd_vbase, wcam_pd_dma_bytes);
	}
	if (res.error == 0 && stopped) {
		wcam_dev_ready = 0u;
		wcam_pd_ready_flags = single_pd_flags;
		wcam_dev_cap.dma_address = wcam_buf_pbase[0];
		wcam_dev_cap.flags = ANNIBALE_CAM_CAPTURE_COMPLETE;
		wcam_dev_cap.state = ANNIBALE_CAM_CAPTURE_STOPPED;
		wcam_dev_cap.sequence = seq + 1u;
		wcam_dev_dma_verified = true;
	} else {
		wcam_dev_cap.error = res.error != 0 ? (uint32_t)res.error : EIO;
		wcam_dev_cap.state = stopped ? ANNIBALE_CAM_CAPTURE_FAILED : ANNIBALE_CAM_CAPTURE_HELD;
	}
}

static int
wcam_dev_read(dev_t dev __unused, struct uio *uio, int ioflag __unused)
{
	struct annibale_camera_frame frame;
	lck_mtx_lock(wcam_dev_lock);
	if (!wcam_dev_open_flag) {
		lck_mtx_unlock(wcam_dev_lock);
		return EIO;
	}
	if (!wcam_dev_dma_verified || !ANNIBALE_CAM_CAPTURE_HAS_FRAME(&wcam_dev_cap) || wcam_dev_tab == NULL) {
		int err = wcam_dev_cap.error != 0 ? (int)wcam_dev_cap.error : EAGAIN;
		lck_mtx_unlock(wcam_dev_lock);
		return err;
	}
	if (uio_resid(uio) < (user_ssize_t)sizeof(frame)) {
		lck_mtx_unlock(wcam_dev_lock);
		return EINVAL;
	}
	bzero(&frame, sizeof(frame));
	memcpy(frame.magic, ANNIBALE_CAMERA_MAGIC, sizeof(frame.magic));
	frame.header_bytes = sizeof(frame);
	frame.width = wcam_dev_cap.width;
	frame.height = wcam_dev_cap.height;
	frame.stride = wcam_dev_cap.stride;
	frame.format = 1u;
	frame.bayer = wcam_dev_out_bayer();
	frame.black = WCAM_IMX615_BLACK_10BIT;
	frame.sequence = wcam_dev_cap.sequence;
	frame.time = wcam_dev_cap.time;
	frame.exposure_lines = wcam_dev_shown[2][1] ? wcam_dev_shown[2][1] : wcam_dev_applied_exp;
	frame.line_ns = WCAM_IMX615_LINE_NS;
	frame.gain = wcam_dev_shown[2][2] ? wcam_dev_shown[2][2] : wcam_dev_applied_gain;
	frame.gain_unity = WCAM_IMX615_GAIN_UNITY;
	frame.gain_max = WCAM_IMX615_GAIN_MAX;
	frame.frame_lines = wcam_dev_shown[2][0] ? wcam_dev_shown[2][0] : wcam_dev_applied_fll;
	frame.frame_lines_min = WCAM_IMX615_FLL_MIN;
	frame.frame_lines_max = WCAM_IMX615_FLL_MAX;
	frame.margin = WCAM_IMX615_MARGIN;
	frame.sensor = wcam_dev_out_sensor();
	bool is_rear = (frame.sensor == 1u || frame.sensor == 3u || frame.sensor == 4u);
	frame.focus = (is_rear && wcam_rear_vcm_active) ? wcam_dev_shown[1][3] : ANNIBALE_CAMERA_NO_FOCUS;
	if (is_rear) {
		uint8_t rslot = (frame.sensor == 1u) ? WCAM_REAR_SLOT_MAIN_LYT808 :
		    (frame.sensor == 3u) ? WCAM_REAR_SLOT_UW_IMX581 : WCAM_REAR_SLOT_TELE_OV64B40;
		struct wcam_tab eff;
		wcam_dev_effective_tab(wcam_dev_tab, &eff);
		frame.black = 64u;
		frame.line_ns = wcam_rear_line_ns(&eff);
		frame.frame_lines_min = eff.frame_length;
		frame.frame_lines_max = frame.frame_lines_min * WCAM_LYT808_FLL_FACTOR;
		frame.margin = wcam_rear_margin(rslot);
		frame.gain_max = wcam_rear_gain_max(rslot);
		if (frame.sensor == 1u && (wcam_pd_ready_flags & ANNIBALE_CAM_PD_VALID) != 0u && wcam_pd_bytes != 0u) {
			frame.pd_width = wcam_pd_width;
			frame.pd_height = wcam_pd_height;
			frame.pd_stride = wcam_pd_stride;
			frame.pd_bytes = wcam_pd_bytes;
		}
		frame.pd_flags = (frame.sensor == 1u) ? wcam_pd_ready_flags : 0u;
	}

	int err = uiomove((caddr_t)&frame, (int)sizeof(frame), uio);
	if (err == 0 && uio_resid(uio) > 0) {
		vm_offset_t src = wcam_buf_vbase + (vm_offset_t)wcam_dev_ready * WCAM_SLOT_SIZE;
		/* PROFILE requires native geometry and stride. No format relabelling,
		 * partial rows or zero-padded regions on an incompatible request. */
		user_ssize_t copy = MIN(uio_resid(uio), (user_ssize_t)wcam_dev_cap.bytes);
		err = uiomove((caddr_t)src, (int)copy, uio);
	}
	if (err == 0 && frame.sensor == 1u && (wcam_pd_ready_flags & ANNIBALE_CAM_PD_VALID) != 0u &&
	    wcam_pd_bytes != 0u && wcam_pd_vbase != 0 && wcam_dev_ready < wcam_pd_slots && uio_resid(uio) > 0) {
		vm_offset_t pd_src = wcam_pd_vbase + (vm_offset_t)wcam_dev_ready * WCAM_PD_SLOT_SIZE;
		user_ssize_t pd_copy = MIN(uio_resid(uio), (user_ssize_t)wcam_pd_bytes);
		err = uiomove((caddr_t)pd_src, (int)pd_copy, uio);
	}
	lck_mtx_unlock(wcam_dev_lock);
	return err;
}

static int
wcam_dev_write(dev_t dev __unused, struct uio *uio, int ioflag __unused)
{
	struct annibale_camera_command cmd;
	if (uio_resid(uio) < (user_ssize_t)sizeof(cmd)) {
		return EINVAL;
	}
	int err = uiomove((caddr_t)&cmd, (int)sizeof(cmd), uio);
	if (err != 0) {
		return err;
	}
	if (cmd.command == ANNIBALE_CAMERA_PROFILE) {
		struct annibale_camera_profile prof;
		if ((cmd.bytes != ANNIBALE_CAMERA_FRONT_PROFILE_BYTES && cmd.bytes != ANNIBALE_CAMERA_BACK_PROFILE_BYTES) || cmd.a != 0u || cmd.b != 0u || cmd.c != 0u || cmd.d != 0u ||
		    uio_resid(uio) != (user_ssize_t)cmd.bytes) {
			return EINVAL;
		}
		err = uiomove((caddr_t)&prof, (int)sizeof(prof), uio);
		if (err != 0) {
			return err;
		}
		uint8_t sink[256];
		while (uio_resid(uio) > 0) {
			user_ssize_t chunk = MIN(uio_resid(uio), (user_ssize_t)sizeof(sink));
			err = uiomove((caddr_t)sink, (int)chunk, uio);
			if (err != 0) {
				return err;
			}
		}
		uint32_t expected_mode = 0u, expected_bytes = 0u, expected_bayer = 0u;
		if (prof.sensor == 1u) {
			expected_mode = 24u;
			expected_bytes = ANNIBALE_CAMERA_BACK_PROFILE_BYTES;
			expected_bayer = 0u;    /* LYT-808 RGGB */
		} else if (prof.sensor == 2u) {
			expected_mode = 4u;
			expected_bytes = ANNIBALE_CAMERA_FRONT_PROFILE_BYTES;
			expected_bayer = WCAM_IMX615_BAYER_RGGB;
		} else if (prof.sensor == 3u) {
			expected_mode = 1u;
			expected_bytes = ANNIBALE_CAMERA_FRONT_PROFILE_BYTES;
			expected_bayer = 3u;    /* IMX581 mode 1 (0x0101=0x03) BGGR */
		} else if (prof.sensor == 4u) {
			expected_mode = 21u;
			expected_bytes = ANNIBALE_CAMERA_FRONT_PROFILE_BYTES;
			expected_bayer = 2u;    /* OV64B40 mode 21 GBRG */
		} else {
			return EINVAL;
		}
		if (memcmp(prof.magic, ANNIBALE_CAMERA_PROFILE_MAGIC, sizeof(prof.magic)) ||
		    prof.bytes != cmd.bytes || prof.mode != expected_mode || prof.bytes != expected_bytes) {
			return EINVAL;
		}
		lck_mtx_lock(wcam_dev_lock);
		if (!wcam_dev_open_flag || wcam_dev_held() || wcam_dev_prof_active) {
			lck_mtx_unlock(wcam_dev_lock);
			return EBUSY;
		}
		const struct wcam_tab *t = (prof.sensor == 1u) ? wcam_back_tab :
		    (prof.sensor == 2u) ? wcam_front_tab :
		    (prof.sensor == 3u) ? wcam_uw_tab : wcam_tele_tab;
		const struct wcam_reg *t_regs = (prof.sensor == 1u) ? wcam_back_regs :
		    (prof.sensor == 2u) ? wcam_front_regs :
		    (prof.sensor == 3u) ? wcam_uw_regs : wcam_tele_regs;
		const struct wcam_power *t_pwr = (prof.sensor == 1u) ? wcam_back_power :
		    (prof.sensor == 2u) ? wcam_front_power :
		    (prof.sensor == 3u) ? wcam_uw_power : wcam_tele_power;
		bool rear = (prof.sensor == 1u || prof.sensor == 3u || prof.sensor == 4u);
		uint8_t rslot = (prof.sensor == 1u) ? WCAM_REAR_SLOT_MAIN_LYT808 :
		    (prof.sensor == 3u) ? WCAM_REAR_SLOT_UW_IMX581 : WCAM_REAR_SLOT_TELE_OV64B40;
		uint32_t stride = 0;
		uint32_t dma = t ? wcam_calc_dma_bytes(t->width, t->height, &stride) : 0u;
		if (!dma || prof.width != t->width || prof.height != t->height ||
		    prof.stride != stride || prof.bayer != expected_bayer ||
		    prof.data_type != 0x2bu || prof.lane_count != t->lanes ||
		    prof.fps_milli != t->fps_milli || prof.frame_length != t->frame_length ||
		    memcmp(prof.source_sha256, t->source_sha256, sizeof(prof.source_sha256))) {
			lck_mtx_unlock(wcam_dev_lock);
			return EINVAL;
		}
		wcam_dev_tab = t;
		wcam_dev_regs = t_regs;
		wcam_dev_pwr = t_pwr;
		uint32_t margin = rear ? wcam_rear_margin(rslot) : WCAM_IMX615_MARGIN;
		wcam_dev_fll = rear ? t->frame_length : (t->frame_length >= WCAM_IMX615_FLL_MIN ? t->frame_length : WCAM_IMX615_FLL_MIN);
		wcam_dev_exp_lines = wcam_dev_fll > margin ? wcam_dev_fll - margin : 1000u;
		wcam_dev_gain = WCAM_IMX615_GAIN_UNITY * 4u;
		wcam_dma_bytes = dma;
		wcam_stride = stride;
		wcam_dev_prof_active = true;
		wcam_dev_rear_hw_mode = 0u;
		wcam_rear_settle_override = rear ? prof.settle_count : 0u;
		wcam_dev_prof_width = prof.width;
		wcam_dev_prof_height = prof.height;
		wcam_dev_prof_stride = prof.stride;
		wcam_dev_prof_bayer = prof.bayer;
		wcam_dev_prof_sensor = prof.sensor;
		wcam_dev_cap.width = prof.width;
		wcam_dev_cap.height = prof.height;
		wcam_dev_cap.stride = prof.stride;
		wcam_dev_cap.bytes = prof.stride * prof.height;
		say("dev profile installed: sensor=%u mode=%u %ux%u stride=%u bayer=%u (native RAW10)\n",
		    prof.sensor, prof.mode, prof.width, prof.height, prof.stride, prof.bayer);
		lck_mtx_unlock(wcam_dev_lock);
		return 0;
	}
	if (cmd.bytes != 0u || uio_resid(uio) != 0) {
		return EINVAL;
	}
	lck_mtx_lock(wcam_dev_lock);
	if (wcam_dev_held()) {
		err = EBUSY;
	} else if (cmd.command == ANNIBALE_CAMERA_EXPOSURE) {
		if (cmd.a == 0u || cmd.b == 0u) {
			err = EINVAL;
		} else if (wcam_dev_prof_sensor == 1u || wcam_dev_prof_sensor == 3u || wcam_dev_prof_sensor == 4u) {
			uint8_t rslot = (wcam_dev_prof_sensor == 1u) ? WCAM_REAR_SLOT_MAIN_LYT808 :
			    (wcam_dev_prof_sensor == 3u) ? WCAM_REAR_SLOT_UW_IMX581 : WCAM_REAR_SLOT_TELE_OV64B40;
			uint32_t margin = wcam_rear_margin(rslot);
			uint32_t gain_max = wcam_rear_gain_max(rslot);
			uint32_t fll_min = 2380u;
			if (wcam_dev_tab != NULL && wcam_dev_tab->frame_length != 0u) {
				struct wcam_tab eff;
				wcam_dev_effective_tab(wcam_dev_tab, &eff);
				fll_min = eff.frame_length;
			}
			uint32_t fll_max = fll_min * WCAM_LYT808_FLL_FACTOR;
			uint32_t fll = cmd.c >= fll_min ? MIN(cmd.c, fll_max) : fll_min;
			uint32_t exp_max = fll > margin ? fll - margin : 4u;
			uint32_t exp_min = (rslot == WCAM_REAR_SLOT_UW_IMX581) ? 5u : 4u;
			if (rslot == WCAM_REAR_SLOT_TELE_OV64B40) {
				fll &= ~1u;
			}
			wcam_dev_fll = fll;
			wcam_dev_exp_lines = MIN(MAX(cmd.a, exp_min), exp_max);
			if (rslot == WCAM_REAR_SLOT_TELE_OV64B40) {
				wcam_dev_exp_lines &= ~1u;
				if (wcam_dev_exp_lines < 4u) {
					wcam_dev_exp_lines = 4u;
				}
			}
			wcam_dev_gain = MIN(MAX(cmd.b, WCAM_IMX615_GAIN_UNITY), gain_max);
			err = 0;
		} else {
			uint32_t fll = cmd.c >= WCAM_IMX615_FLL_MIN ?
			    MIN(cmd.c, WCAM_IMX615_FLL_MAX) : WCAM_IMX615_FLL_MIN;
			wcam_dev_fll = fll;
			wcam_dev_exp_lines = MIN(MAX(cmd.a, 4u), fll - WCAM_IMX615_MARGIN);
			wcam_dev_gain = MIN(MAX(cmd.b, WCAM_IMX615_GAIN_UNITY), WCAM_IMX615_GAIN_MAX);
			err = 0;
		}
	} else if (cmd.command == ANNIBALE_CAMERA_FOCUS) {
		if (wcam_dev_prof_sensor == 1u || wcam_dev_prof_sensor == 3u || wcam_dev_prof_sensor == 4u) {
			uint32_t pos = cmd.a > WCAM_REAR_VCM_DAC_MAX ? WCAM_REAR_VCM_DAC_MAX : cmd.a;
			wcam_rear_vcm_target = pos;
			err = 0;
		} else {
			err = 0;
		}
	} else if (cmd.command == ANNIBALE_CAMERA_SENSOR) {
		if (cmd.a == 1u && wcam_dev_prof_sensor == 1u && wcam_dev_tab == wcam_back_tab) {
			if (wcam_dev_tab != NULL && wcam_dev_tab->output_pixel_clock == 1373620000u &&
			    (cmd.b == ~0u || cmd.b == 0u || cmd.b == 24u ||
			     wcam_rear_lyt808_mode_spec(cmd.b) != NULL)) {
				err = wcam_rear_switch_mode_locked(cmd.b);
			} else if (cmd.b == ~0u || cmd.b == 0u || cmd.b == 24u ||
			    (wcam_dev_tab != NULL && cmd.b == wcam_dev_tab->mode)) {
				err = 0;
			} else {
				err = ENOTSUP;
			}
		} else {
			err = (cmd.a == wcam_dev_prof_sensor) ? 0 : ENOTSUP;
		}
	} else {
		err = ENOTSUP;
	}
	lck_mtx_unlock(wcam_dev_lock);
	return err;
}

static int
wcam_dev_ioctl(dev_t dev __unused, u_long cmd, caddr_t data, int flags __unused, struct proc *p __unused)
{
	if (data == NULL) {
		return EINVAL;
	}
	switch (cmd) {
	case CAMIOC_CAPTURE:
		lck_mtx_lock(wcam_dev_lock);
		wcam_dev_capture_locked();
		if (wcam_dev_cap.sequence <= 2u || wcam_dev_cap.error) {
			say("capture sensor=%u seq=%llu state=%u flags=%#x err=%u buf=%#x rx=%#x path=%#x\n",
			    wcam_dev_prof_sensor, (unsigned long long)wcam_dev_cap.sequence, wcam_dev_cap.state,
			    wcam_dev_cap.flags, wcam_dev_cap.error, wcam_dev_cap.buf_done, wcam_dev_cap.rx_irq, wcam_dev_cap.path_irq);
		}
		memcpy(data, &wcam_dev_cap, sizeof(wcam_dev_cap));
		lck_mtx_unlock(wcam_dev_lock);
		return 0;
	case CAMIOC_G_INFO: {
		struct annibale_camera_info *info = (struct annibale_camera_info *)data;
		lck_mtx_lock(wcam_dev_lock);
		bzero(info, sizeof(*info));
		uint32_t fl = ANNIBALE_CAM_INFO_FLAG_FRONT_MODE4;
		if (wcam_dev_prof_active) fl |= ANNIBALE_CAM_INFO_FLAG_NATIVE_PROFILE;
		if (wcam_back_tab) fl |= ANNIBALE_CAM_INFO_FLAG_BACK_MODE24;
		if (wcam_wide_chip_id) fl |= ANNIBALE_CAM_INFO_FLAG_WIDE_DETECTED;
		/* Multi-cam readiness bits: ONLY advertised when BOTH sensor table and HW probe succeeded! */
		if (wcam_uw_tab != NULL && wcam_uw_chip_id == 0x0581u && wcam_phy2 != 0) {
			fl |= ANNIBALE_CAM_INFO_FLAG_UW_READY;
		}
		if (wcam_tele_tab != NULL && wcam_tele_chip_id == 0x6442u && wcam_phy0 != 0) {
			fl |= ANNIBALE_CAM_INFO_FLAG_TELE_READY;
		}
		info->wide_chip_id = wcam_wide_chip_id;
		info->wide_slave = wcam_back_tab ? (uint8_t)wcam_back_tab->slave : 0u;
		if (wcam_smmu_ready) {
			fl |= ANNIBALE_CAM_INFO_FLAG_SMMU_BYPASS;
		}
		if (wcam_front_chip_id != 0u) {
			fl |= ANNIBALE_CAM_INFO_FLAG_FRONT_DETECTED;
		}
		if (wcam_dev_dma_verified) {
			fl |= ANNIBALE_CAM_INFO_FLAG_HW_DMA_VERIFIED;
		}
		info->flags = fl;
		info->front_chip_id = wcam_front_chip_id != 0u ? wcam_front_chip_id : 0x0615u;
		info->front_slave = 0x10u;
		info->active_sensor = (uint8_t)wcam_dev_prof_sensor;
		info->smmu_slot = wcam_smmu_slot;
		info->csid_hw_ver = wcam_cached_csid_ver;
		info->ife_hw_ver = wcam_cached_vfe_ver;
		lck_mtx_unlock(wcam_dev_lock);
		return 0;
	}
	case CAMIOC_G_EEPROM: {
		struct annibale_camera_eeprom *req = (struct annibale_camera_eeprom *)data;
		lck_mtx_lock(wcam_dev_lock);
		int err = (wcam_dev_prof_sensor == 1u) ? wcam_rear_eeprom_ioctl(req) : ENOENT;
		lck_mtx_unlock(wcam_dev_lock);
		return err;
	}
	default:
		return ENOTTY;
	}
}

static const struct cdevsw wcam_dev_cdevsw = {
	.d_open = wcam_dev_open,
	.d_close = wcam_dev_close,
	.d_read = wcam_dev_read,
	.d_write = wcam_dev_write,
	.d_ioctl = wcam_dev_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_type = 0,
};

static void
wcam_register_dev_bridge(void)
{
	if (wcam_dev_registered) {
		return;
	}
	wcam_dev_lck_grp = lck_grp_alloc_init("waffle-cam", LCK_GRP_ATTR_NULL);
	wcam_dev_lock = lck_mtx_alloc_init(wcam_dev_lck_grp, LCK_ATTR_NULL);
	int major = cdevsw_add(-1, &wcam_dev_cdevsw);
	if (major >= 0 &&
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "annibale-camera") != NULL) {
		wcam_dev_registered = true;
		say("/dev/annibale-camera registered on waffle (IMX615 SM8650 bridge)\n");
	} else {
		say("warning: failed to register /dev/annibale-camera on waffle\n");
	}
}

/* ---- Pre-return orderly camera stop (runs before psci_smp_stop_others()) --------------------------- */

void annibale_waffle_camera_orderly_stop(void);

void
annibale_waffle_camera_orderly_stop(void)
{
	if (wcam_dev_lock == NULL) {
		return;
	}
	__atomic_store_n(&wcam_return_stopping, true, __ATOMIC_RELEASE);
	__atomic_store_n(&wcam_dev_abort, true, __ATOMIC_RELEASE);
	bool locked = false;
	for (int tries = 0; tries < 200; tries++) {
		if (lck_mtx_try_lock(wcam_dev_lock)) {
			locked = true;
			break;
		}
		ms(5);
	}
	if (!locked) {
		say("orderly stop: wcam_dev_lock busy after 1000ms; deferring to lockless quiesce\n");
		return;
	}
	if (wcam_dev_open_flag && !wcam_dev_held()) {
		const struct wcam_reg *off = (wcam_dev_tab != NULL && wcam_dev_regs != NULL) ?
		    (wcam_dev_regs + wcam_dev_tab->init_count + wcam_dev_tab->mode_count +
		    wcam_dev_tab->on_count) : NULL;
		if (wcam_dev_cap.state == ANNIBALE_CAM_CAPTURE_STREAMING ||
		    wcam_sensor_streaming || wcam_path_configured || wcam_submitted) {
			bool ok = wcam_dev_stop(wcam_dev_tab, off, true);
			say("orderly stop: active stream stopped ok=%d\n", ok ? 1 : 0);
			if (!ok) {
				wcam_dev_cap.state = ANNIBALE_CAM_CAPTURE_HELD;
				wcam_dev_cap.error = EIO;
			} else {
				bzero(&wcam_dev_cap, sizeof(wcam_dev_cap));
				wcam_dev_dma_verified = false;
			}
		}
		wcam_dev_open_flag = false;
		wcam_dev_prof_active = false;
		wcam_dev_rear_hw_mode = 0u;
		wcam_pd_ready_flags = 0u;
		wcam_pd_frame_flags = 0u;
	}
	lck_mtx_unlock(wcam_dev_lock);
}

/* ---- Lockless loader-return quiesce hook (called by annibale_camera_return_quiesce on waffle) ------- */

bool
annibale_waffle_camera_return_quiesce(void)
{
	if (wcam_cpas == 0 && wcam_smmu_slot == 0xffu && wcam_smmu_bank == 0xffu) {
		return true;
	}
	if (wcam_dev_cap.state == ANNIBALE_CAM_CAPTURE_HELD || wcam_reset_failed || wcam_smmu_sync_failed) {
		say("return quiesce fail: cap_state=%d reset_failed=%d smmu_sync_failed=%d\n",
		    (int)wcam_dev_cap.state, wcam_reset_failed ? 1 : 0, wcam_smmu_sync_failed ? 1 : 0);
		return false;
	}
	/* Hold active + all rear sensors in reset and gate sensor MCLKs before resetting CSID/WM0/WM1
	 * so in-flight MIPI packets cannot stall the CSID reset or WM FIFO drain on a mid-stream return. */
	uint8_t qslot = (wcam_rear_active_slot < sizeof(wcam_rear_sensors) / sizeof(wcam_rear_sensors[0])) ?
	    wcam_rear_active_slot : WCAM_REAR_SLOT_MAIN_LYT808;
	if (tlmm != 0) {
		wr(GPIO_IO(PIN_RESET), 0u);
		if (wcam_rear_pins) {
			wr(GPIO_IO(wcam_rear_sensors[qslot].reset_pin), 0u);
			for (size_t i = 0; i < sizeof(wcam_rear_sensors) / sizeof(wcam_rear_sensors[0]); i++) {
				wr(GPIO_IO(wcam_rear_sensors[i].reset_pin), 0u);
			}
		}
	}
	if (camcc != 0 && gcc != 0 && (wcam_rd(gcc, GCC_CAMERA_AHB_CBCR) & (1u << 31)) == 0u) {
		if (wcam_rear_pins) {
			uint32_t amcbcr = wcam_rear_sensors[qslot].mclk_cbcr;
			wcam_wr(camcc, amcbcr, wcam_rd(camcc, amcbcr) & ~1u);
			for (size_t i = 0; i < sizeof(wcam_rear_sensors) / sizeof(wcam_rear_sensors[0]); i++) {
				uint32_t mcbcr = wcam_rear_sensors[i].mclk_cbcr;
				wcam_wr(camcc, mcbcr, wcam_rd(camcc, mcbcr) & ~1u);
			}
		}
		wcam_wr(camcc, CAMCC_MCLK4_CBCR, wcam_rd(camcc, CAMCC_MCLK4_CBCR) & ~1u);
	}
	if (wcam_submitted || wcam_path_configured) {
		wcam_spin_us(10000u);
		if (wcam_csid == 0 || !wcam_csid_clks_on) {
			say("return quiesce fail: csid_clks csid=%d clks_on=%d\n",
			    wcam_csid != 0 ? 1 : 0, wcam_csid_clks_on ? 1 : 0);
			return false;
		}
		/* Quiesce active WM0/WM1 paths before CSID reset so busmaster DMA cannot stall reset. */
		wcam_wr(wcam_csid, WCAM_CSID_PATH_CFG0, 0u);
		wcam_wr(wcam_csid, WCAM_WM0_CFG, 0u);
		if (wcam_pd_configured) {
			wcam_wr(wcam_csid, WCAM_CSID_RDI1_PATH_CFG0, 0u);
			wcam_wr(wcam_csid, WCAM_WM1_CFG, 0u);
		}
		wcam_wr(wcam_csid, WCAM_CSID_TOP_CLEAR, 1u);
		wcam_wr(wcam_csid, WCAM_CSID_IRQ_CMD, 1u);
		if (!wcam_spin_poll(wcam_csid, WCAM_CSID_TOP_STATUS, 1u, 0u, 5000u)) {
			say("return quiesce fail: top_clear status=%#x\n",
			    wcam_rd(wcam_csid, WCAM_CSID_TOP_STATUS));
			return false;
		}
		wcam_wr(wcam_csid, WCAM_CSID_TOP_MASK, 1u);
		wcam_wr(wcam_csid, WCAM_CSID_RX_CFG0, 0u);
		wcam_wr(wcam_csid, WCAM_CSID_RX_CFG1, 0u);
		wcam_wr(wcam_csid, WCAM_CSID_RESET_CFG, 0x11u);
		wcam_wr(wcam_csid, WCAM_CSID_RESET_CMD, 2u);
		if (!wcam_spin_poll(wcam_csid, WCAM_CSID_TOP_STATUS, 1u, 1u, 50000u)) {
			wcam_reset_failed = true;
			say("return quiesce fail: csid_reset status=%#x\n",
			    wcam_rd(wcam_csid, WCAM_CSID_TOP_STATUS));
			return false;
		}
		wcam_wr(wcam_csid, WCAM_CSID_TOP_CLEAR, 1u);
		wcam_wr(wcam_csid, WCAM_CSID_IRQ_CMD, 1u);
		wcam_wr(wcam_csid, WCAM_CSID_PATH_CFG0, 0u);
		wcam_wr(wcam_csid, WCAM_WM0_CFG, 0u);
		bool pd_ok = wcam_pd_stop_and_drain(true);
		uint32_t rx0 = wcam_rd(wcam_csid, WCAM_CSID_RX_CFG0);
		uint32_t path0 = wcam_rd(wcam_csid, WCAM_CSID_PATH_CFG0);
		uint32_t wm0 = wcam_rd(wcam_csid, WCAM_WM0_CFG);
		bool fifo_ok = wcam_spin_poll(wcam_csid, WCAM_WM0_FIFO, UINT32_MAX, 0u, 50000u);
		if (!pd_ok || rx0 != 0u || path0 != 0u || wm0 != 0u || !fifo_ok) {
			say("return quiesce fail: pd_or_wm0_fifo pd=%d rx0=%#x path0=%#x wm0=%#x fifo=%#x\n",
			    pd_ok ? 1 : 0, rx0, path0, wm0, wcam_rd(wcam_csid, WCAM_WM0_FIFO));
			return false;
		}
		wcam_submitted = false;
		wcam_path_configured = false;
	}
	if (wcam_smmu_slot != 0xffu) {
		if (wcam_smmu == 0) {
			say("return quiesce fail: smmu_unmapped slot=%u\n", wcam_smmu_slot);
			return false;
		}
		uint32_t fault = WCAM_SMMU_NSH | WCAM_SMMU_FAULT;
		wcam_wr(wcam_smmu, WCAM_SMMU_S2CR(wcam_smmu_slot), fault);
		if (wcam_rd(wcam_smmu, WCAM_SMMU_S2CR(wcam_smmu_slot)) != fault) {
			say("return quiesce fail: smmu_s2cr slot=%u val=%#x\n",
			    wcam_smmu_slot, wcam_rd(wcam_smmu, WCAM_SMMU_S2CR(wcam_smmu_slot)));
			return false;
		}
		wcam_wr(wcam_smmu, WCAM_SMMU_TLBGSYNC, 0u);
		if (!wcam_spin_poll(wcam_smmu, WCAM_SMMU_TLBGSTATUS, 1u, 0u, 10000u)) {
			wcam_smmu_sync_failed = true;
			say("return quiesce fail: smmu_sync1 status=%#x\n",
			    wcam_rd(wcam_smmu, WCAM_SMMU_TLBGSTATUS));
			return false;
		}
		wcam_wr(wcam_smmu, WCAM_SMMU_SMR(wcam_smmu_slot), 0u);
		if (wcam_rd(wcam_smmu, WCAM_SMMU_SMR(wcam_smmu_slot)) != 0u) {
			say("return quiesce fail: smmu_smr slot=%u val=%#x\n",
			    wcam_smmu_slot, wcam_rd(wcam_smmu, WCAM_SMMU_SMR(wcam_smmu_slot)));
			return false;
		}
		wcam_wr(wcam_smmu, WCAM_SMMU_TLBGSYNC, 0u);
		if (!wcam_spin_poll(wcam_smmu, WCAM_SMMU_TLBGSTATUS, 1u, 0u, 10000u)) {
			wcam_smmu_sync_failed = true;
			say("return quiesce fail: smmu_sync2 status=%#x\n",
			    wcam_rd(wcam_smmu, WCAM_SMMU_TLBGSTATUS));
			return false;
		}
		wcam_smmu_slot = 0xffu;
		wcam_smmu_ready = false;
	}
	if (wcam_smmu_bank != 0xffu && wcam_smmu != 0 && !wcam_smmu_bank_free(wcam_smmu_bank)) {
		wcam_wr(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_SCTLR, 0u);
		if ((wcam_rd(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_SCTLR) & 1u) != 0u) {
			say("return quiesce fail: smmu_sctlr bank=%u val=%#x\n",
			    wcam_smmu_bank, wcam_rd(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_SCTLR));
			return false;
		}
		wcam_wr(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_TLBIASID, wcam_smmu_bank);
		wcam_wr(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_TLBSYNC, 0u);
		if (!wcam_spin_poll(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_TLBSTATUS, 1u, 0u, 10000u)) {
			wcam_smmu_sync_failed = true;
			say("return quiesce fail: smmu_cb_sync bank=%u status=%#x\n",
			    wcam_smmu_bank, wcam_rd(wcam_smmu, wcam_smmu_cb_offset + WCAM_SMMU_TLBSTATUS));
			return false;
		}
	}
	if (camcc != 0 && gcc != 0 && (wcam_rd(gcc, GCC_CAMERA_AHB_CBCR) & (1u << 31)) == 0u) {
		wcam_wr(camcc, CAMCC_TITAN_TOP_GDSCR, wcam_rd(camcc, CAMCC_TITAN_TOP_GDSCR) | 1u);
	}
	wcam_rear_ois_quiesce();
	wcam_dev_open_flag = false;
	wcam_dev_rear_hw_mode = 0u;
	wcam_sensor_streaming = false;
	wcam_csid_clks_on = false;
	return true;
}

#endif /* ANNIBALE_CAMERA_WAFFLE_INC */
