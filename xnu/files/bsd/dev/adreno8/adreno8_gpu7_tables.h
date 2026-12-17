/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2021, The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * The Adreno 750's (gen7_9_1) start tables, as numbers: GBIF and always-on clock gating
 * (adreno-gpulist.h gen7_0_0_gbif_regs, gen7_2_0_ao_hwcg_regs), protected register spans
 * (gen7_9_0_protected_regs) and the power-up register lists (adreno_gen7.c
 * gen7_ifpc_pwrup_reglist, gen7_9_x_ifpc_pwrup_reglist, gen7_pwrup_reglist), with register
 * names resolved through gen7_reg.h. Source: OnePlusOSS sm8650 graphics-kernel,
 * branch oneplus/sm8650_v_15.0.0_oneplus12. Generated; do not edit by hand.
 */
#ifndef _DEV_ADRENO8_GPU7_TABLES_H
#define _DEV_ADRENO8_GPU7_TABLES_H

static const struct a8_reg_pair a7_gbif[] = {
	{ 0x03c03, 0x00071620 },
	{ 0x03c04, 0x00071620 },
	{ 0x03c05, 0x00071620 },
	{ 0x03c06, 0x00071620 },
	{ 0x00011, 0x02120212 },
};

static const struct a8_reg_pair a7_ao_hwcg[] = {
	{ 0x23b09, 0x00020202 },
	{ 0x23b0a, 0x00010111 },
	{ 0x23b0b, 0x00005555 },
};

static const struct a8_protect_span a7_protected[] = {
	{ 0x0850, 0x00000, 0x004ff, 0 },
	{ 0x0851, 0x0050b, 0x00563, 0 },
	{ 0x0852, 0x00584, 0x006c1, 0 },
	{ 0x0853, 0x00706, 0x00706, 0 },
	{ 0x0854, 0x00720, 0x0073f, 0 },
	{ 0x0855, 0x00760, 0x007ff, 0 },
	{ 0x0856, 0x00800, 0x00882, 1 },
	{ 0x0857, 0x008a0, 0x008a8, 1 },
	{ 0x0858, 0x008ab, 0x00a40, 0 },
	{ 0x0859, 0x00900, 0x0094d, 1 },
	{ 0x085a, 0x0098d, 0x00a3f, 1 },
	{ 0x085b, 0x00a41, 0x00bff, 1 },
	{ 0x085c, 0x00df0, 0x00df1, 1 },
	{ 0x085d, 0x00e01, 0x00e01, 1 },
	{ 0x085e, 0x00e07, 0x00e0f, 1 },
	{ 0x085f, 0x02840, 0x03cc3, 1 },
	{ 0x0860, 0x03cc4, 0x05cc3, 0 },
	{ 0x0861, 0x08630, 0x087ff, 1 },
	{ 0x0862, 0x08e00, 0x08e00, 1 },
	{ 0x0863, 0x08e08, 0x08e08, 1 },
	{ 0x0864, 0x08e50, 0x08e6f, 1 },
	{ 0x0865, 0x08e79, 0x09100, 1 },
	{ 0x0866, 0x09624, 0x097ff, 1 },
	{ 0x0867, 0x09b0b, 0x09dff, 0 },
	{ 0x0868, 0x09e1a, 0x09e1b, 1 },
	{ 0x0869, 0x09e40, 0x09e40, 1 },
	{ 0x086a, 0x09e64, 0x09e64, 1 },
	{ 0x086b, 0x09e70, 0x09e71, 1 },
	{ 0x086c, 0x09e78, 0x09fff, 1 },
	{ 0x086d, 0x0a630, 0x0a7ff, 1 },
	{ 0x086e, 0x0ae02, 0x0ae02, 1 },
	{ 0x086f, 0x0ae50, 0x0ae5f, 1 },
	{ 0x0870, 0x0ae66, 0x0ae69, 1 },
	{ 0x0871, 0x0ae6f, 0x0ae72, 1 },
	{ 0x0872, 0x0b602, 0x0b607, 1 },
	{ 0x0873, 0x0ec00, 0x0fbff, 1 },
	{ 0x0874, 0x0fc00, 0x11bff, 0 },
	{ 0x0875, 0x18400, 0x1857f, 0 },
	{ 0x0876, 0x18580, 0x1a57f, 1 },
	{ 0x0877, 0x1a580, 0x1c57f, 1 },
	{ 0x0878, 0x1c580, 0x1e57f, 1 },
	{ 0x0879, 0x1f400, 0x1f843, 1 },
	{ 0x087a, 0x1f844, 0x1f8b7, 0 },
	{ 0x087b, 0x1f87f, 0x1f8a2, 1 },
	{ 0x087c, 0x1f8b8, 0x218b7, 1 },
	{ 0x087d, 0x27800, 0x2787f, 1 },
	{ 0x087e, 0x27880, 0x27c01, 0 },
	{ 0x087f, 0x27c02, 0x27c02, 1 },
};

/* gen7_ifpc_pwrup_reglist: CP_PROTECT_REG + 0..47 (the first generation of this table had them all 0x850) */
static const uint32_t a7_powerup_ifpc[] = {
	0x0b604, 0x0ae02, 0x00843, 0x0084f, 0x00b09, 0x00850,
	0x00851, 0x00852, 0x00853, 0x00854, 0x00855, 0x00856,
	0x00857, 0x00858, 0x00859, 0x0085a, 0x0085b, 0x0085c,
	0x0085d, 0x0085e, 0x0085f, 0x00860, 0x00861, 0x00862,
	0x00863, 0x00864, 0x00865, 0x00866, 0x00867, 0x00868,
	0x00869, 0x0086a, 0x0086b, 0x0086c, 0x0086d, 0x0086e,
	0x0086f, 0x00870, 0x00871, 0x00872, 0x00873, 0x00874,
	0x00875, 0x00876, 0x00877, 0x00878, 0x00879, 0x0087a,
	0x0087b, 0x0087c, 0x0087d, 0x0087e, 0x0087f, 0x0098d,
};

static const uint32_t a7_powerup_ifpc_9x[] = {
	0x0b609, 0x0b60a, 0x0b60b, 0x0b60c,
};

static const uint32_t a7_powerup[] = {
	0x00e09, 0x00e0a, 0x00e07, 0x00e08, 0x00e0b, 0x00e0c,
	0x00e0d, 0x00e0e, 0x00e17, 0x00e01, 0x08e08, 0x08e28,
	0x08602, 0x08e50, 0x00e3a, 0x00e19, 0x0b602,
};

/* gen7_reg.h offsets (dwords from the GPU base, 0x3d00000) used by the gen7 start. The
 * GEN7_GMU_* and GEN7_GPU_GMU_AO_* ones are reached through GMU() like their gen8 peers. */
#define A7_RBBM_GBIF_HALT 0x016
#define A7_RBBM_INTERFACE_HANG_INT_CNTL 0x01f
#define A7_RBBM_INT_0_MASK 0x038
#define A7_RBBM_CLOCK_CNTL_GLOBAL 0x0ad
#define A7_RBBM_CGC_GLOBAL_LOAD_CMD 0x11e
#define A7_RBBM_CGC_P2S_TRIG_CMD 0x11f
#define A7_RBBM_CGC_P2S_STATUS 0x122
#define A7_RBBM_INT_0_STATUS 0x201
#define A7_RBBM_STATUS 0x210
#define A7_RBBM_STATUS3 0x213
#define A7_RBBM_PERFCTR_GPU_BUSY_MASKED 0x50b
#define A7_CP_RB_BASE 0x800
#define A7_CP_RB_CNTL 0x802
#define A7_CP_RB_RPTR 0x806
#define A7_CP_RB_WPTR 0x807
#define A7_CP_SQE_CNTL 0x808
#define A7_CP_CP2GMU_STATUS 0x812
#define A7_CP_HW_FAULT 0x821
#define A7_CP_INTERRUPT_STATUS 0x823
#define A7_CP_PROTECT_STATUS 0x824
#define A7_CP_SQE_INSTR_BASE_LO 0x830
#define A7_CP_CHICKEN_DBG 0x841
#define A7_CP_APRIV_CNTL 0x844
#define A7_CP_PROTECT_CNTL 0x84f
#define A7_CP_SQE_STAT_ADDR 0x908
#define A7_CP_SQE_STAT_DATA 0x909
#define A7_CP_IB1_BASE 0x928
#define A7_CP_IB1_REM_SIZE 0x92a
#define A7_CP_IB2_BASE 0x92b
#define A7_CP_IB2_REM_SIZE 0x92d
#define A7_CP_RL_ERROR_DETAILS_0 0x9b4
#define A7_CP_BV_PROTECT_STATUS 0xa61
#define A7_CP_BV_HW_FAULT 0xa64
#define A7_CP_BV_SQE_STAT_ADDR 0xa87
#define A7_CP_BV_SQE_STAT_DATA 0xa88
#define A7_CP_BV_APRIV_CNTL 0xad0
#define A7_CP_LPAC_PROTECT_CNTL 0xb09
#define A7_CP_LPAC_APRIV_CNTL 0xb31
#define A7_CP_AQE_INSTR_BASE_LO_0 0xb70
#define A7_CP_AQE_APRIV_CNTL 0xb78
#define A7_UCHE_MODE_CNTL 0xe01
#define A7_UCHE_WRITE_THRU_BASE_LO 0xe07
#define A7_UCHE_WRITE_THRU_BASE_HI 0xe08
#define A7_UCHE_TRAP_BASE_LO 0xe09
#define A7_UCHE_TRAP_BASE_HI 0xe0a
#define A7_UCHE_GMEM_RANGE_MIN_LO 0xe0b
#define A7_UCHE_GMEM_RANGE_MIN_HI 0xe0c
#define A7_UCHE_GMEM_RANGE_MAX_LO 0xe0d
#define A7_UCHE_GMEM_RANGE_MAX_HI 0xe0e
#define A7_UCHE_DBG_CNTL_1 0xe12
#define A7_UCHE_CACHE_WAYS 0xe17
#define A7_UCHE_CLIENT_PF 0xe19
#define A7_UCHE_GBIF_GX_CONFIG 0xe3a
#define A7_UCHE_CMDQ_CONFIG 0xe3c
#define A7_GBIF_CX_CONFIG 0x3c00
#define A7_GBIF_HALT 0x3c45
#define A7_GRAS_NC_MODE_CNTL 0x8602
#define A7_RB_NC_MODE_CNTL 0x8e08
#define A7_RBBM_NC_MODE_CNTL 0x534 /* a6xx.xml RBBM_NC_MODE_CNTL, A6XX-A7XX: the macrotile mode */
#define A7_RB_CMP_DBG_ECO_CNTL 0x8e28
#define A7_RB_CONTEXT_SWITCH_GMEM_SAVE_RESTORE 0x8e50
#define A7_SP_NC_MODE_CNTL 0xae02
#define A7_TPL1_DBG_ECO_CNTL1 0xb602
#define A7_TPL1_NC_MODE_CNTL 0xb604
#define A7_TPL1_BICUBIC_WEIGHTS_TABLE_1 0xb609
#define A7_RBBM_SECVID_TRUST_CNTL 0xf400
#define A7_RBBM_SECVID_TSB_TRUSTED_BASE_LO 0xf800
#define A7_RBBM_SECVID_TSB_TRUSTED_BASE_HI 0xf801
#define A7_RBBM_SECVID_TSB_TRUSTED_SIZE 0xf802
#define A7_RBBM_SECVID_TSB_CNTL 0xf803
#define A7_GMU_POWER_COUNTER_ENABLE 0x1f840
#define A7_GMU_POWER_COUNTER_SELECT_0 0x1f841
#define A7_GMU_POWER_COUNTER_SELECT_1 0x1f842
#define A7_GMU_AO_GPU_CX_BUSY_MASK 0x23b0e

/* adreno_gen7.h GEN7_INT_MASK error bits (same positions as gen8) and the CP_INT_* bits of
 * adreno_gen7.c: BR 0,1,2,4,6,7; LPAC 8..12; BV 13..17. */
#define A7_CP_ERROR_MASK 0x0003ffd7u
/* gen7_9_1: 3 MiB GMEM at ALIGN(3 MiB, 16 MiB); highest bank bit 16 (LPDDR5X); UBWC 4, MAL 32. */
#define A7_UCHE_GMEM_BASE 0x01000000u
#define A7_GMEM_SIZE 0x00300000u

#endif
