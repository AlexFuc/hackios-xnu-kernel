#ifndef _ANNIBALE_WAFFLE_LOWDMA_H_
#define _ANNIBALE_WAFFLE_LOWDMA_H_

/*
 * Centralized <4 GiB lowdma physical layout for OnePlus 12 (waffle / SM8650).
 *
 * Canonical observed window: lowdma=0xbd1d1000, lowdma_mb=128 (low_end=0xc51d1000).
 * All sub-regions are disjoint and verified at compile time via _Static_assert.
 */

#define WAFFLE_LOWDMA_CANON_BASE        0xbd1d1000ULL
#define WAFFLE_LOWDMA_CANON_SIZE        0x08000000ULL /* 128 MiB */
#define WAFFLE_LOWDMA_CANON_END         (WAFFLE_LOWDMA_CANON_BASE + WAFFLE_LOWDMA_CANON_SIZE)

/* 1. Wi-Fi WCN7850 MHI (96 MiB from lowdma base) */
#define WAFFLE_LOWDMA_WIFI_OFF          0x00000000ULL
#define WAFFLE_LOWDMA_WIFI_SIZE         0x06000000ULL

/* 2. ADSP FastRPC heap + staging (15 MiB, ceiling at canonical 0xc4300000) */
#define WAFFLE_LOWDMA_ADSP_BASE         0xc3400000ULL
#define WAFFLE_LOWDMA_ADSP_SIZE         0x00f00000ULL
#define WAFFLE_LOWDMA_ADSP_END          (WAFFLE_LOWDMA_ADSP_BASE + WAFFLE_LOWDMA_ADSP_SIZE)

/* 3. Modem MEMSHARE + TZ unassign scratch + RMTFS (4 MiB) */
#define WAFFLE_LOWDMA_MODEM_FLOOR_OFF   0x070c0000ULL
#define WAFFLE_LOWDMA_MODEM_TOP_RESERVE 0x0012c000ULL
#define WAFFLE_LOWDMA_MODEM_MIN_SPAN    0x0752c000ULL
#define WAFFLE_LOWDMA_MODEM_TZ_SCRATCH  0x00010000ULL /* 64 KiB */
#define WAFFLE_LOWDMA_MEMSHARE_BASE     0xc4300000ULL
#define WAFFLE_LOWDMA_MEMSHARE_SIZE     0x00900000ULL /* 9 MiB (incl. 64 KiB scratch) */
#define WAFFLE_LOWDMA_RMTFS_BASE        0xc4c00000ULL
#define WAFFLE_LOWDMA_RMTFS_SIZE        0x00400000ULL /* 4 MiB */

/* 3b. IPA dedicated 8 KiB QMAP DL RX buffer pool (768 KiB: 92 x 8448 B, strictly below AudioReach) */
#define WAFFLE_LOWDMA_IPA_RX_POOL_BASE  0xc5000000ULL
#define WAFFLE_LOWDMA_IPA_RX_POOL_SIZE  0x000c0000ULL

/* 4. AudioReach shared buffer (64 KiB) */
#define WAFFLE_LOWDMA_AUDIOREACH_BASE   0xc50d1000ULL
#define WAFFLE_LOWDMA_AUDIOREACH_SIZE   0x00010000ULL

/* 5. IPA GSI DMA arena (512 KiB: rings + 128 TX bufs + fallback RX) & TZ header slots (192 KiB) */
#define WAFFLE_LOWDMA_IPA_GSI_BASE      0xc5100000ULL
#define WAFFLE_LOWDMA_IPA_GSI_SIZE      0x00080000ULL
#define WAFFLE_LOWDMA_IPA_TZ_HDR_BASE   0xc51a1000ULL
#define WAFFLE_LOWDMA_IPA_TZ_HDR_SIZE   0x00030000ULL

/* Compile-time non-overlap & <4 GiB boundary invariants on canonical 128 MiB layout */
_Static_assert(WAFFLE_LOWDMA_CANON_END <= 0x100000000ULL,
    "waffle lowdma must stay strictly below 4 GiB");
_Static_assert(WAFFLE_LOWDMA_CANON_BASE + WAFFLE_LOWDMA_WIFI_SIZE <= WAFFLE_LOWDMA_ADSP_BASE,
    "waffle lowdma: Wi-Fi MHI overlaps ADSP FastRPC");
_Static_assert(WAFFLE_LOWDMA_ADSP_END <= WAFFLE_LOWDMA_MEMSHARE_BASE,
    "waffle lowdma: ADSP FastRPC overlaps Modem MEMSHARE");
_Static_assert(WAFFLE_LOWDMA_MEMSHARE_BASE + WAFFLE_LOWDMA_MEMSHARE_SIZE <= WAFFLE_LOWDMA_RMTFS_BASE,
    "waffle lowdma: Modem MEMSHARE overlaps RMTFS");
_Static_assert(WAFFLE_LOWDMA_RMTFS_BASE + WAFFLE_LOWDMA_RMTFS_SIZE <= WAFFLE_LOWDMA_IPA_RX_POOL_BASE,
    "waffle lowdma: Modem RMTFS overlaps IPA RX pool");
_Static_assert(WAFFLE_LOWDMA_IPA_RX_POOL_BASE + WAFFLE_LOWDMA_IPA_RX_POOL_SIZE <= WAFFLE_LOWDMA_AUDIOREACH_BASE,
    "waffle lowdma: IPA RX pool overlaps AudioReach");
_Static_assert(WAFFLE_LOWDMA_AUDIOREACH_BASE + WAFFLE_LOWDMA_AUDIOREACH_SIZE <= WAFFLE_LOWDMA_IPA_GSI_BASE,
    "waffle lowdma: AudioReach overlaps IPA GSI DMA");
_Static_assert(WAFFLE_LOWDMA_IPA_GSI_BASE + WAFFLE_LOWDMA_IPA_GSI_SIZE <= WAFFLE_LOWDMA_IPA_TZ_HDR_BASE,
    "waffle lowdma: IPA GSI DMA overlaps IPA TZ header slots");
_Static_assert(WAFFLE_LOWDMA_IPA_TZ_HDR_BASE + WAFFLE_LOWDMA_IPA_TZ_HDR_SIZE <= WAFFLE_LOWDMA_CANON_END,
    "waffle lowdma: IPA TZ header slots exceed lowdma_end");

#endif /* _ANNIBALE_WAFFLE_LOWDMA_H_ */
