#ifndef _ANNIBALE_WAFFLE_MODEM_INC_
#define _ANNIBALE_WAFFLE_MODEM_INC_

/*
 * OnePlus 12 (waffle, SM8650 / pineapple) MPSS baseband remoteproc bring-up
 * and strictly read-only UFS + RAM shadow RMTFS support.
 *
 * Silicon-verified hardware truth (live-dts.txt, dmesg-coloros.txt, stock qcom_q6v5_pas.ko):
 *   - remoteproc-mss@04080000 ("qcom,pineapple-modem-pas"):
 *       FW  PAS ID 4  ("modem.mdt")     -> mpss_region@8bc00000        (0x0f400000, 244 MiB)
 *       DTB PAS ID 38 ("modem_dtb.mdt") -> q6_mpss_dtb_region@9b000000 (0x00080000, 512 KiB)
 *   - mpss_dsm_mem_reg (3 regions, exclusive VMID_MSS_MSA = 15, PERM_RW = 6):
 *       [0] mpss_dsm_region@86b00000      (0x04900000, 73 MiB)
 *       [1] mpss_dsm_region_2@8b400000    (0x00800000,  8 MiB)
 *       [2] qlink_logging_region@84800000 (0x00200000,  2 MiB)
 *   - RMTFS (qcom,rmtfs_sharedmem@0): 4 MiB dynamic <4 GiB shared buffer (lowdma arena,
 *       shared HLOS+MSA). UFS partitions modemst1/modemst2/fsg/fsc are STRICTLY READ-ONLY;
 *       all MPSS RMTFS writes land in kernel RAM shadow buffers only.
 *   - SMEM 0x81d00000 (2 MiB, APPS=0 <-> MPSS=1), TCSR HW lock 0x01f43000 (mutex 3),
 *       IPCC 0x00406000 (client 2, sig 0 GLINK / sig 2 SMP2P), SMP2P items 428/435,
 *       crash reason SMEM item 421, AOSS QMP 0x0c300000, RPMh cx.lvl/mss.lvl/CE0/SH0/MC0.
 *
 * Included by bsd/dev/annibale/annibale_modem.c under KERNEL or ANNIBALE_MODEM_WAFFLE_TEST.
 */

/* Absolute Safety Iron Rule: UFS baseband partitions on OnePlus 12 (waffle) are NEVER written. */
#define WAFFLE_RMTFS_UFS_READONLY       1u
_Static_assert(WAFFLE_RMTFS_UFS_READONLY == 1u,
    "waffle RMTFS must unconditionally forbid UFS writes");

/* ---- SM8650 (pineapple / waffle) MPSS hardware truth constants -------------------------------------- */

#define WAFFLE_MPSS_FW_MEM_PHYS         0x8bc00000ULL
#define WAFFLE_MPSS_FW_MEM_SIZE         0x0f400000ULL   /* 244 MiB (mpss_region@8bc00000) */
#define WAFFLE_MPSS_DTB_MEM_PHYS        0x9b000000ULL
#define WAFFLE_MPSS_DTB_MEM_SIZE        0x00080000ULL   /* 512 KiB (q6_mpss_dtb_region@9b000000) */

#define WAFFLE_MPSS_DSM1_MEM_PHYS       0x86b00000ULL
#define WAFFLE_MPSS_DSM1_MEM_SIZE       0x04900000ULL   /*  73 MiB (mpss_dsm_region@86b00000) */
#define WAFFLE_MPSS_DSM2_MEM_PHYS       0x8b400000ULL
#define WAFFLE_MPSS_DSM2_MEM_SIZE       0x00800000ULL   /*   8 MiB (mpss_dsm_region_2@8b400000) */
#define WAFFLE_MPSS_DSM3_MEM_PHYS       0x84800000ULL
#define WAFFLE_MPSS_DSM3_MEM_SIZE       0x00200000ULL   /*   2 MiB (qlink_logging_region@84800000) */
#define WAFFLE_MPSS_DSM_COUNT           3u
#define WAFFLE_MPSS_DSM_ALL_MASK        ((1u << WAFFLE_MPSS_DSM_COUNT) - 1u)

#define WAFFLE_MPSS_FW_PAS_ID           4u
#define WAFFLE_MPSS_DTB_PAS_ID          38u             /* 0x26 (pineapple_mpss_resource+0x1c) */
#define WAFFLE_MPSS_SMEM_PHYS           0x81d00000ULL
#define WAFFLE_MPSS_SMEM_SIZE           0x00200000ULL
#define WAFFLE_MPSS_IPCC_PHYS           0x00406000ULL
#define WAFFLE_MPSS_IPCC_SIZE           0x00001000ULL
#define WAFFLE_MPSS_TCSR_LOCK_PHYS      0x01f43000ULL

#define WAFFLE_RMTFS_PART_MAX_CAP       0x01000000u     /* 16 MiB upper cap per baseband EFS part */
#define WAFFLE_MDT_MAX_PROBE_SIZE       0x00010000u     /* 64 KiB MDT metadata header cap */
#define WAFFLE_JSN_MAX_PROBE_SIZE       0x00004000u     /* 16 KiB servreg .jsn cap */
#define WAFFLE_SERVREG_MODEM_DEFAULT    180u
#define WAFFLE_QMI_RMTFS_FORCE_SYNC     0x0006u

#define WAFFLE_TZ_SCM_64                (1ULL << 30)
#define WAFFLE_TZ_SCM_SIP               (2ULL << 24)
#define WAFFLE_TZ_SCM_MP_ASSIGN         ((0x0cULL << 8) | 0x16ULL)
#define WAFFLE_TZ_SCM_MP_ASSIGN_ARGS    0x1117ULL
#define WAFFLE_TZ_VMID_HLOS             3u
#define WAFFLE_TZ_PERM_RW               6u

extern bool annibale_ufs_fat16_fw_read(const char *name, uint64_t *size_out,
    volatile void *dst_buf, uint64_t dst_cap);

struct waffle_modem_dsm_region {
	const char *name;
	uint64_t    phys;
	uint64_t    size;
};

static const struct waffle_modem_dsm_region g_waffle_mpss_dsm[WAFFLE_MPSS_DSM_COUNT] = {
	{ "mpss_dsm1",     WAFFLE_MPSS_DSM1_MEM_PHYS, WAFFLE_MPSS_DSM1_MEM_SIZE },
	{ "mpss_dsm2",     WAFFLE_MPSS_DSM2_MEM_PHYS, WAFFLE_MPSS_DSM2_MEM_SIZE },
	{ "qlink_logging", WAFFLE_MPSS_DSM3_MEM_PHYS, WAFFLE_MPSS_DSM3_MEM_SIZE },
};

struct waffle_modem_platform_info {
	uint64_t fw_phys, fw_size, dtb_phys, dtb_size, smem_phys, smem_size, ipcc_phys, tcsr_lock_phys;
	uint32_t fw_pas_id, dtb_pas_id, dsm_count, rmtfs_shared_size;
	bool     ufs_readonly_enforced;
};

static const struct waffle_modem_platform_info g_waffle_modem_platform = {
	WAFFLE_MPSS_FW_MEM_PHYS, WAFFLE_MPSS_FW_MEM_SIZE, WAFFLE_MPSS_DTB_MEM_PHYS, WAFFLE_MPSS_DTB_MEM_SIZE,
	WAFFLE_MPSS_SMEM_PHYS, WAFFLE_MPSS_SMEM_SIZE, WAFFLE_MPSS_IPCC_PHYS, WAFFLE_MPSS_TCSR_LOCK_PHYS,
	WAFFLE_MPSS_FW_PAS_ID, WAFFLE_MPSS_DTB_PAS_ID, WAFFLE_MPSS_DSM_COUNT, RMTFS_SHARED_SIZE,
	(WAFFLE_RMTFS_UFS_READONLY != 0u),
};

struct waffle_modem_state_t {
	uint32_t mode;                  /* 0=disabled, 1=read-only preflight, 2=full bring-up */
	bool     qteels_enabled;        /* waffle_modem_qteels=1 (default false: avoid RPMB) */
	bool     preflight_done, preflight_ok, stage2_armed, mem_map_ok, lowdma_ok;
	uint64_t lowdma_rmtfs_pa, lowdma_memshare_pa, lowdma_memshare_sz;
	bool     fw_dtb_ok, fw_modem_ok, fw_ipa_ok;
	uint64_t fw_dtb_span, fw_modem_span;
	uint32_t servreg_modem_inst;
	uint32_t part_ok_mask;          /* bit i: rmtfs_parts[i] verified read-only on UFS */
	uint32_t part_bytes[RMTFS_PART_COUNT];
	uint32_t rmtfs_parts_preloaded;
	uint64_t rmtfs_shadow_writes, rmtfs_shadow_write_bytes;
	uint64_t rmtfs_shadow_reads, rmtfs_ufs_reads, rmtfs_force_syncs;
	uint64_t rmtfs_ro_ufs_wr_cnt;   /* invariant: strictly 0 */
	bool     smem_part_ok, shutdown_done;
	uint32_t dsm_assigned_mask;
	vm_offset_t tz_unassign_va;
	uint64_t tz_unassign_pa;
	bool     tz_unassign_from_kmem;
};

static struct waffle_modem_state_t g_waffle_modem = {
	.servreg_modem_inst = WAFFLE_SERVREG_MODEM_DEFAULT,
};

static char sysctl_waffle_modem_status[256] =
    "mode=0 ro_ufs=1 preflight=0 armed=0 mem=0 fw=0/0 parts=0/4 shadow_wr=0 shadow_rd=0 ufs_wr=0 dsm=0";

SYSCTL_STRING(_kern_annibale, OID_AUTO, waffle_modem, CTLFLAG_RD | CTLFLAG_LOCKED,
    sysctl_waffle_modem_status, sizeof(sysctl_waffle_modem_status),
    "OnePlus 12 (SM8650) MPSS and read-only RAM shadow RMTFS status");

static void
waffle_modem_sync_sysctl(void)
{
	unsigned ok_parts = 0;

	for (unsigned i = 0; i < RMTFS_PART_COUNT; i++) {
		if ((g_waffle_modem.part_ok_mask & (1u << i)) != 0u) {
			ok_parts++;
		}
	}
	snprintf(sysctl_waffle_modem_status, sizeof(sysctl_waffle_modem_status),
	    "mode=%u ro_ufs=%u preflight=%u/%u armed=%u mem=%u lowdma=%u fw=%u/%u parts=%u/4 "
	    "preloaded=%u shadow_wr=%llu shadow_rd=%llu ufs_rd=%llu ufs_wr=%llu dsm=%#x inst=%u stop=%u",
	    g_waffle_modem.mode, WAFFLE_RMTFS_UFS_READONLY,
	    g_waffle_modem.preflight_done ? 1u : 0u, g_waffle_modem.preflight_ok ? 1u : 0u,
	    g_waffle_modem.stage2_armed ? 1u : 0u, g_waffle_modem.mem_map_ok ? 1u : 0u,
	    g_waffle_modem.lowdma_ok ? 1u : 0u,
	    g_waffle_modem.fw_dtb_ok ? 1u : 0u, g_waffle_modem.fw_modem_ok ? 1u : 0u,
	    ok_parts, g_waffle_modem.rmtfs_parts_preloaded,
	    (unsigned long long)g_waffle_modem.rmtfs_shadow_writes,
	    (unsigned long long)g_waffle_modem.rmtfs_shadow_reads,
	    (unsigned long long)g_waffle_modem.rmtfs_ufs_reads,
	    (unsigned long long)g_waffle_modem.rmtfs_ro_ufs_wr_cnt,
	    g_waffle_modem.dsm_assigned_mask, g_waffle_modem.servreg_modem_inst,
	    g_waffle_modem.shutdown_done ? 1u : 0u);
}

static uint32_t waffle_modem_servreg_inst(void) {
	return g_waffle_modem.servreg_modem_inst != 0u ? g_waffle_modem.servreg_modem_inst : WAFFLE_SERVREG_MODEM_DEFAULT;
}
static bool waffle_modem_qteels_wanted(void) { return g_waffle_modem.qteels_enabled; }
static void waffle_modem_record_rmtfs_sync(void) { g_waffle_modem.rmtfs_force_syncs++; waffle_modem_sync_sysctl(); }

static void
waffle_modem_record_rmtfs_op(uint32_t part_idx, bool is_write, bool from_shadow, uint64_t bytes)
{
	(void)part_idx;
	if (is_write) {
		g_waffle_modem.rmtfs_shadow_writes++;
		g_waffle_modem.rmtfs_shadow_write_bytes += bytes;
	} else if (from_shadow) {
		g_waffle_modem.rmtfs_shadow_reads++;
	} else {
		g_waffle_modem.rmtfs_ufs_reads++;
	}
	waffle_modem_sync_sysctl();
}

/* ---- Read-only SM8650 memory map & lowdma validation ------------------------------------------------ */

static bool
waffle_ranges_overlap(uint64_t a0, uint64_t asz, uint64_t b0, uint64_t bsz)
{
	if (asz == 0 || bsz == 0) return false;
	if (a0 + asz < a0 || b0 + bsz < b0) return true;
	return a0 < b0 + bsz && b0 < a0 + asz;
}

static bool
waffle_modem_check_memory_map(void)
{
	static const struct waffle_modem_dsm_region mpss_regions[] = {
		{ "mpss_region", WAFFLE_MPSS_FW_MEM_PHYS, WAFFLE_MPSS_FW_MEM_SIZE },
		{ "q6_mpss_dtb_region", WAFFLE_MPSS_DTB_MEM_PHYS, WAFFLE_MPSS_DTB_MEM_SIZE },
		{ "mpss_dsm_region", WAFFLE_MPSS_DSM1_MEM_PHYS, WAFFLE_MPSS_DSM1_MEM_SIZE },
		{ "mpss_dsm_region_2", WAFFLE_MPSS_DSM2_MEM_PHYS, WAFFLE_MPSS_DSM2_MEM_SIZE },
		{ "qlink_logging_region", WAFFLE_MPSS_DSM3_MEM_PHYS, WAFFLE_MPSS_DSM3_MEM_SIZE },
	};
	static const struct waffle_modem_dsm_region peer_regions[] = {
		{ "smem_region", 0x81d00000ULL, 0x00200000ULL },
		{ "ipa_fw_gsi", 0x9b080000ULL, 0x0001a000ULL },
		{ "camera_region", 0x9b300000ULL, 0x00800000ULL },
		{ "video_region", 0x9bb00000ULL, 0x00800000ULL },
		{ "q6_adsp_dtb_region", 0x9de80000ULL, 0x00080000ULL },
		{ "adspslpi_region", 0x9df00000ULL, 0x05280000ULL },
	};
	const unsigned n_mpss = (unsigned)(sizeof(mpss_regions) / sizeof(mpss_regions[0]));
	const unsigned n_peer = (unsigned)(sizeof(peer_regions) / sizeof(peer_regions[0]));
	bool ok = true;

	for (unsigned i = 0; i < n_mpss; i++) {
		uint64_t p = mpss_regions[i].phys, s = mpss_regions[i].size;
		if ((p & 0xfffULL) != 0 || (s & 0xfffULL) != 0 || s == 0 || p + s < p || p + s > 0x100000000ULL) {
			printf("annibale-modem: waffle memmap INVALID %s=%#llx/%#llx\n",
			    mpss_regions[i].name, (unsigned long long)p, (unsigned long long)s);
			ok = false;
		}
		for (unsigned j = i + 1u; j < n_mpss; j++) {
			if (waffle_ranges_overlap(p, s, mpss_regions[j].phys, mpss_regions[j].size)) ok = false;
		}
		for (unsigned j = 0; j < n_peer; j++) {
			if (waffle_ranges_overlap(p, s, peer_regions[j].phys, peer_regions[j].size)) ok = false;
		}
	}

	uint64_t low = 0, mb = 0;
	g_waffle_modem.lowdma_ok = false;
	g_waffle_modem.lowdma_rmtfs_pa = g_waffle_modem.lowdma_memshare_pa = g_waffle_modem.lowdma_memshare_sz = 0;
	if (PE_parse_boot_argn("lowdma", &low, sizeof(low)) && PE_parse_boot_argn("lowdma_mb", &mb, sizeof(mb)) &&
	    low >= 0x80000000ULL && mb >= 64ULL && mb <= 1024ULL) {
		uint64_t low_end = low + (mb << 20);
		if (low_end <= 0x100000000ULL && low_end >= low + 0x0752c000ULL) {
			uint64_t arena_top = (low_end - 0x0012c000ULL) & ~0xfffffULL;
			uint64_t safe_floor = (low + 0x070c0000ULL + 0xfffffULL) & ~0xfffffULL;
			if (arena_top > safe_floor + RMTFS_SHARED_SIZE) {
				uint64_t rmtfs_pa = arena_top - RMTFS_SHARED_SIZE;
				uint64_t avail = rmtfs_pa - safe_floor;
				uint64_t msz = avail > MEMSHARE_LOWDMA_SIZE ? MEMSHARE_LOWDMA_SIZE : avail;
				uint64_t arena_pa = rmtfs_pa - msz, arena_sz = arena_top - arena_pa;
				bool disjoint = true;
				for (unsigned i = 0; i < n_mpss && disjoint; i++)
					disjoint = !waffle_ranges_overlap(arena_pa, arena_sz, mpss_regions[i].phys, mpss_regions[i].size);
				for (unsigned i = 0; i < n_peer && disjoint; i++)
					disjoint = !waffle_ranges_overlap(arena_pa, arena_sz, peer_regions[i].phys, peer_regions[i].size);
				if (disjoint) {
					g_waffle_modem.lowdma_rmtfs_pa = rmtfs_pa;
					g_waffle_modem.lowdma_memshare_sz = msz;
					g_waffle_modem.lowdma_memshare_pa = arena_pa;
					g_waffle_modem.lowdma_ok = true;
				}
			}
		}
	}
	g_waffle_modem.mem_map_ok = ok;
	return ok;
}

/* ---- Read-only UFS EFS partition probe & tail-safe RAM shadow preload ------------------------------- */

static uint32_t
waffle_rmtfs_probe_part_size(const char *part_name, uint32_t max_cap, int *first_err_out)
{
	uint8_t sec[RMTFS_SECTOR_SIZE];
	int err = annibale_ufs_part_read(part_name, 0u, sec, sizeof(sec));

	if (first_err_out != NULL) {
		*first_err_out = err;
	}
	uint32_t max_sectors = max_cap / RMTFS_SECTOR_SIZE;
	if (err != 0 || max_sectors == 0u) {
		return 0u;
	}
	if (annibale_ufs_part_read(part_name, (uint64_t)(max_sectors - 1u) * RMTFS_SECTOR_SIZE,
	    sec, sizeof(sec)) == 0) {
		return max_sectors * RMTFS_SECTOR_SIZE;
	}
	uint32_t lo = 1u, hi = max_sectors;
	while (lo + 1u < hi) {
		uint32_t mid = lo + (hi - lo) / 2u;
		if (annibale_ufs_part_read(part_name, (uint64_t)(mid - 1u) * RMTFS_SECTOR_SIZE,
		    sec, sizeof(sec)) == 0) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	return lo * RMTFS_SECTOR_SIZE;
}

static bool
waffle_rmtfs_preload_shadow(struct rmtfs_part_desc *p)
{
	vm_offset_t va = 0;

	if (p == NULL) {
		return false;
	}
	if (p->shadow != NULL && p->shadow_loaded) {
		return true;
	}
	if (p->shadow == NULL) {
		if (kmem_alloc(kernel_map, &va, p->max_bytes, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
		    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			return false;
		}
		p->shadow = (uint8_t *)va;
	}

	uint32_t off = 0u, step = 65536u;
	while (off < p->max_bytes) {
		uint32_t rem = p->max_bytes - off;
		uint32_t chunk = rem < step ? rem : step;
		int err = annibale_ufs_part_read(p->ufs_part, off, p->shadow + off, chunk);
		if (err == 0) {
			off += chunk;
			g_waffle_modem.rmtfs_ufs_reads++;
			annibale_mpss_discovery_add(MPSS_DISCOVERY_RMTFS_PRELOAD, chunk / RMTFS_SECTOR_SIZE);
			continue;
		}
		if (err == EINVAL && step > RMTFS_SECTOR_SIZE) {
			step = (step > 4096u) ? 4096u : RMTFS_SECTOR_SIZE;
			continue;
		}
		bool absent_or_eof = (err == EINVAL || err == ENOENT);
		annibale_mpss_discovery_add(MPSS_DISCOVERY_RMTFS_PRELOAD_MISSING,
		    (p->max_bytes - off) / RMTFS_SECTOR_SIZE);
		if (off == 0u || !absent_or_eof) {
			printf("annibale-modem: waffle rmtfs shadow preload %s stopped at %#x (err=%d)\n",
			    p->ufs_part, off, err);
		}
		if (!absent_or_eof) {
			return false;
		}
		bzero(p->shadow + off, p->max_bytes - off);
		break;
	}
	p->shadow_loaded = true;
	printf("annibale-modem: waffle rmtfs RAM shadow armed for %s (loaded=%u KiB / cap=%u KiB; UFS READ-ONLY)\n",
	    p->ufs_part, off / 1024u, p->max_bytes / 1024u);
	waffle_modem_sync_sysctl();
	return true;
}

static unsigned
waffle_rmtfs_probe_all_parts(void)
{
	unsigned ok_cnt = 0;

	g_waffle_modem.part_ok_mask = 0u;
	for (unsigned i = 0; i < RMTFS_PART_COUNT; i++) {
		int err = 0;
		uint32_t sz = waffle_rmtfs_probe_part_size(rmtfs_parts[i].ufs_part,
		    WAFFLE_RMTFS_PART_MAX_CAP, &err);
		g_waffle_modem.part_bytes[i] = sz;
		if (sz > 0u) {
			g_waffle_modem.part_ok_mask |= (1u << i);
			ok_cnt++;
			if (rmtfs_parts[i].shadow == NULL && sz > rmtfs_parts[i].max_bytes &&
			    sz <= WAFFLE_RMTFS_PART_MAX_CAP) {
				rmtfs_parts[i].max_bytes = sz;
			}
		}
		printf("annibale-modem: waffle UFS part %-8s ro_probe=%s size=%u KiB (err=%d, ufs_wr=0)\n",
		    rmtfs_parts[i].ufs_part, sz > 0u ? "ok" : "missing", sz / 1024u, err);
	}
	waffle_modem_sync_sysctl();
	return ok_cnt;
}

static unsigned
waffle_rmtfs_preload_all(void)
{
	unsigned loaded = 0;

	for (unsigned i = 0; i < RMTFS_PART_COUNT; i++) {
		if (waffle_rmtfs_preload_shadow(&rmtfs_parts[i])) {
			loaded++;
		}
	}
	g_waffle_modem.rmtfs_parts_preloaded = loaded;
	waffle_modem_sync_sysctl();
	return loaded;
}

/* ---- Read-only ELF32 MDT & .jsn servreg parsers (no strstr / memchr / strrchr) ---------------------- */

struct waffle_elf32_phdr {
	uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
};

static bool
waffle_modem_probe_mdt(const char *mdt_name, uint64_t region_phys, uint64_t max_region_sz,
    uint64_t *file_sz_out, uint32_t *load_segs_out, uint64_t *span_out)
{
	uint64_t probe_sz = 0, read_sz = 0;

	if (file_sz_out != NULL) *file_sz_out = 0;
	if (load_segs_out != NULL) *load_segs_out = 0;
	if (span_out != NULL) *span_out = 0;
	if (!annibale_ufs_fat16_fw_read(mdt_name, &probe_sz, NULL, 0) ||
	    probe_sz < 52u || probe_sz > WAFFLE_MDT_MAX_PROBE_SIZE) {
		return false;
	}
	uint8_t *buf = kalloc_data(probe_sz, Z_WAITOK);
	if (buf == NULL) {
		return false;
	}
	bool ok = false;
	if (annibale_ufs_fat16_fw_read(mdt_name, &read_sz, buf, probe_sz) &&
	    read_sz >= 52u && read_sz <= probe_sz && memcmp(buf, "\177ELF\1", 5) == 0) {
		uint32_t phnum = (uint32_t)buf[44] | ((uint32_t)buf[45] << 8);
		if (phnum >= 2u && phnum <= 128u && 52u + (uint64_t)phnum * 32u <= read_sz) {
			uint32_t lowest = ~0u, segs = 0;
			bool reloc = false;
			for (uint32_t i = 0; i < phnum; i++) {
				struct waffle_elf32_phdr ph;
				memcpy(&ph, buf + 52u + i * 32u, sizeof(ph));
				if (ph.type != 1u || ((ph.flags >> 24) & 7u) == 2u || ph.memsz == 0u) {
					continue;
				}
				if ((ph.flags & (1u << 27)) != 0u) reloc = true;
				if (ph.paddr < lowest) lowest = ph.paddr;
				segs++;
			}
			if (segs > 0u && lowest != ~0u) {
				uint32_t base_paddr = reloc ? lowest : (uint32_t)region_phys;
				uint64_t highest_off = 0;
				bool valid = true;
				for (uint32_t i = 0; i < phnum; i++) {
					struct waffle_elf32_phdr ph;
					memcpy(&ph, buf + 52u + i * 32u, sizeof(ph));
					if (ph.type != 1u || ((ph.flags >> 24) & 7u) == 2u || ph.memsz == 0u) {
						continue;
					}
					if (ph.paddr < base_paddr || ph.filesz > ph.memsz) {
						valid = false;
						break;
					}
					uint64_t end_off = (uint64_t)(ph.paddr - base_paddr) + ph.memsz;
					if (end_off > highest_off) highest_off = end_off;
				}
				uint64_t span = (highest_off + 0xfffULL) & ~0xfffULL;
				if (valid && span > 0u && span <= max_region_sz) {
					if (file_sz_out != NULL) *file_sz_out = read_sz;
					if (load_segs_out != NULL) *load_segs_out = segs;
					if (span_out != NULL) *span_out = span;
					ok = true;
				}
			}
		}
	}
	kfree_data(buf, probe_sz);
	return ok;
}

static const uint8_t *
waffle_find_bytes(const uint8_t *hay, size_t hay_len, const char *needle)
{
	size_t nlen = strlen(needle);

	if (nlen == 0u || hay_len < nlen) {
		return NULL;
	}
	for (size_t i = 0; i + nlen <= hay_len; i++) {
		if (hay[i] == (uint8_t)needle[0] && memcmp(hay + i, needle, nlen) == 0) {
			return hay + i;
		}
	}
	return NULL;
}

static bool
waffle_parse_jsn_instance(const uint8_t *buf, size_t len, uint32_t *inst_out)
{
	const uint8_t *key = waffle_find_bytes(buf, len, "qmi-instance-id");

	if (key == NULL) {
		return false;
	}
	size_t off = (size_t)(key - buf) + 15u;
	while (off < len && buf[off] != ':') off++;
	if (off >= len) return false;
	off++;
	while (off < len && (buf[off] == ' ' || buf[off] == '\t' || buf[off] == '\r' ||
	    buf[off] == '\n' || buf[off] == '"')) {
		off++;
	}
	if (off >= len || buf[off] < '0' || buf[off] > '9') {
		return false;
	}
	uint32_t val = 0;
	while (off < len && buf[off] >= '0' && buf[off] <= '9') {
		if (val > 6553u) return false;
		val = val * 10u + (uint32_t)(buf[off++] - '0');
	}
	if (val == 0u || val > 65535u) {
		return false;
	}
	*inst_out = val;
	return true;
}

static void
waffle_modem_probe_servreg_jsn(void)
{
	static const char *const cands[] = {
		"image/modemr.jsn", "image/modemuw.jsn", "image/modem_oem.jsn"
	};

	for (unsigned i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
		uint64_t sz = 0, got = 0;
		if (!annibale_ufs_fat16_path_read(cands[i], &sz, NULL, 0) ||
		    sz == 0u || sz > WAFFLE_JSN_MAX_PROBE_SIZE) {
			continue;
		}
		uint8_t *buf = kalloc_data(sz, Z_WAITOK);
		if (buf == NULL) continue;
		if (annibale_ufs_fat16_path_read(cands[i], &got, buf, sz) && got > 0u && got <= sz) {
			uint32_t inst = 0;
			if (waffle_parse_jsn_instance(buf, (size_t)got, &inst)) {
				g_waffle_modem.servreg_modem_inst = inst;
				printf("annibale-modem: waffle servreg %s qmi-instance-id=%u\n", cands[i], inst);
				kfree_data(buf, sz);
				return;
			}
		}
		kfree_data(buf, sz);
	}
	g_waffle_modem.servreg_modem_inst = WAFFLE_SERVREG_MODEM_DEFAULT;
}

/* ---- Local TrustZone HYP_ASSIGN unassign back to HLOS (mirrors qcom_q6v5_pas.ko adsp_stop) ---------- */

struct waffle_tz_assign_mem { uint64_t addr, size; };
struct waffle_tz_assign_perm { uint32_t vmid, perm; uint64_t ctx; uint32_t ctx_size, pad; };

static bool
waffle_tz_ensure_unassign_page(void)
{
	if (g_waffle_modem.tz_unassign_va != 0 && g_waffle_modem.tz_unassign_pa != 0) {
		return true;
	}
	if (modem_dma_arena.memshare_used == 0 && modem_dma_arena.memshare_size >= 0x00600000ULL) {
		uint64_t pa = modem_dma_arena.memshare_base;
		vm_offset_t va = ml_io_map_unmappable((vm_offset_t)pa, 0x1000u, VM_WIMG_DEFAULT);
		if (va != 0) {
			modem_dma_arena.memshare_base += 0x10000ULL;
			modem_dma_arena.memshare_size -= 0x10000ULL;
			g_waffle_modem.tz_unassign_va = va;
			g_waffle_modem.tz_unassign_pa = pa;
			g_waffle_modem.tz_unassign_from_kmem = false;
			return true;
		}
	}
	ppnum_t max_pnum_4g = (ppnum_t)(0xffffffffULL >> PAGE_SHIFT);
	vm_offset_t kva = 0;
	if (kmem_alloc_contig(kernel_map, &kva, PAGE_SIZE, PAGE_MASK, max_pnum_4g, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) == KERN_SUCCESS) {
		uint64_t p0 = kvtophys(kva);
		if (p0 != 0 && (p0 & 0xfffULL) == 0 && p0 + PAGE_SIZE <= 0x100000000ULL) {
			g_waffle_modem.tz_unassign_va = kva;
			g_waffle_modem.tz_unassign_pa = p0;
			g_waffle_modem.tz_unassign_from_kmem = true;
			return true;
		}
		kmem_free(kernel_map, kva, PAGE_SIZE);
	}
	return false;
}

static int64_t
waffle_tz_unassign_to_hlos(uint64_t region_pa, uint64_t region_sz,
    const uint32_t *src_vmids, uint32_t src_cnt, uint64_t *res1_out)
{
	if (res1_out != NULL) *res1_out = 0;
	if (region_sz == 0 || src_vmids == NULL || src_cnt == 0u || src_cnt > 2u) {
		return -1;
	}
#ifdef ANNIBALE_MODEM_WAFFLE_TEST
	extern int64_t waffle_test_tz_unassign(uint64_t pa, uint64_t sz,
	    const uint32_t *src_vmids, uint32_t src_cnt, uint64_t *res1_out);
	return waffle_test_tz_unassign(region_pa, region_sz, src_vmids, src_cnt, res1_out);
#else
	if (g_waffle_modem.tz_unassign_va == 0 || g_waffle_modem.tz_unassign_pa == 0) {
		return -1;
	}
	vm_offset_t va = g_waffle_modem.tz_unassign_va;
	uint64_t pa = g_waffle_modem.tz_unassign_pa;
	uint64_t src_pa = pa + 0x000ULL, mem_pa = pa + 0x040ULL;
	uint64_t dst_pa = pa + 0x080ULL, ext_pa = pa + 0x100ULL;
	uint64_t src_sz = (uint64_t)src_cnt * sizeof(uint32_t);
	struct waffle_tz_assign_mem mem = { .addr = region_pa, .size = region_sz };
	struct waffle_tz_assign_perm dst = { .vmid = WAFFLE_TZ_VMID_HLOS, .perm = WAFFLE_TZ_PERM_RW };
	uint64_t ext[7] = { src_sz, dst_pa, sizeof(dst), 0ULL, 0ULL, 0ULL, 0ULL };

	bzero((void *)va, 0x200u);
	memcpy((void *)(va + 0x000u), src_vmids, (size_t)src_sz);
	memcpy((void *)(va + 0x040u), &mem, sizeof(mem));
	memcpy((void *)(va + 0x080u), &dst, sizeof(dst));
	memcpy((void *)(va + 0x100u), ext, sizeof(ext));
	for (uint32_t off = 0; off < 0x200u; off += 64u) {
		uintptr_t line = (uintptr_t)va + off;
		__asm__ volatile("dc civac, %0" :: "r"(line) : "memory");
	}
	__builtin_arm_dsb(0xf);

	uint64_t x0 = WAFFLE_TZ_SCM_MP_ASSIGN | WAFFLE_TZ_SCM_SIP | WAFFLE_TZ_SCM_64;
	uint64_t x1 = WAFFLE_TZ_SCM_MP_ASSIGN_ARGS;
	uint64_t x2 = mem_pa, x3 = sizeof(mem), x4 = src_pa, x5 = ext_pa, x6 = 0;
	unsigned ebusy = 0;
	for (unsigned tries = 0; tries < 200u; tries++) {
		register uint64_t rx0 __asm__("x0") = x0, rx1 __asm__("x1") = x1;
		register uint64_t rx2 __asm__("x2") = x2, rx3 __asm__("x3") = x3;
		register uint64_t rx4 __asm__("x4") = x4, rx5 __asm__("x5") = x5;
		register uint64_t rx6 __asm__("x6") = x6, rx7 __asm__("x7") = 0;
		__asm__ volatile("smc #0"
		    : "+r"(rx0), "+r"(rx1), "+r"(rx2), "+r"(rx3),
		      "+r"(rx4), "+r"(rx5), "+r"(rx6), "+r"(rx7)
		    : : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		if (rx0 == 1ULL) {
			x0 = 1ULL;
			x6 = rx6;
			continue;
		}
		int64_t sr0 = (rx0 >> 32) == 0 ? (int64_t)(int32_t)rx0 : (int64_t)rx0;
		if ((sr0 == -12 && ebusy < 20u) || sr0 == -3145800) {
			if (sr0 == -12) ebusy++;
			x0 = WAFFLE_TZ_SCM_MP_ASSIGN | WAFFLE_TZ_SCM_SIP | WAFFLE_TZ_SCM_64;
			x6 = 0;
			continue;
		}
		if (res1_out != NULL) *res1_out = rx1;
		return sr0;
	}
	return -1;
#endif
}

static void
waffle_modem_unassign_dsm_to_hlos(void)
{
	const uint32_t msa_only[1] = { MPSS_VMID_MSA };

	for (unsigned i = WAFFLE_MPSS_DSM_COUNT; i > 0u; i--) {
		unsigned idx = i - 1u;
		if ((g_waffle_modem.dsm_assigned_mask & (1u << idx)) == 0u) continue;
		uint64_t res1 = 0;
		int64_t rc = waffle_tz_unassign_to_hlos(g_waffle_mpss_dsm[idx].phys,
		    g_waffle_mpss_dsm[idx].size, msa_only, 1u, &res1);
		printf("annibale-modem: waffle HYP_ASSIGN(->HLOS) %s=(%lld,%#llx)\n",
		    g_waffle_mpss_dsm[idx].name, (long long)rc, (unsigned long long)res1);
		if (rc == 0 && res1 == 0) {
			g_waffle_modem.dsm_assigned_mask &= ~(1u << idx);
		}
	}
	mpss_dsm_assigned = (g_waffle_modem.dsm_assigned_mask == WAFFLE_MPSS_DSM_ALL_MASK);
	waffle_modem_sync_sysctl();
}

static void
waffle_modem_unassign_shared_to_hlos(void)
{
	const uint32_t hlos_msa[2] = { WAFFLE_TZ_VMID_HLOS, MPSS_VMID_MSA };
	const uint32_t msa_only[1] = { MPSS_VMID_MSA };

	if (modem_dma_arena.rmtfs_assigned && modem_dma_arena.rmtfs_pa != 0 && modem_dma_arena.rmtfs_sz != 0) {
		uint64_t res1 = 0;
		int64_t rc = waffle_tz_unassign_to_hlos(modem_dma_arena.rmtfs_pa,
		    modem_dma_arena.rmtfs_sz, hlos_msa, 2u, &res1);
		printf("annibale-modem: waffle HYP_ASSIGN(->HLOS) rmtfs=(%lld,%#llx)\n",
		    (long long)rc, (unsigned long long)res1);
		if (rc == 0 && res1 == 0) {
			modem_dma_arena.rmtfs_assigned = false;
		}
	}
	for (unsigned i = 0; i < MEMSHARE_MAX_CLIENTS; i++) {
		struct memshare_client_slot *c = &memshare_clients[i];
		if (!c->allocated || c->pa == 0 || c->alloc_sz == 0) continue;
		uint64_t res1 = 0;
		int64_t rc = waffle_tz_unassign_to_hlos(c->pa, c->alloc_sz,
		    c->shared ? hlos_msa : msa_only, c->shared ? 2u : 1u, &res1);
		printf("annibale-modem: waffle HYP_ASSIGN(->HLOS) memshare cid=%u=(%lld,%#llx)\n",
		    c->client_id, (long long)rc, (unsigned long long)res1);
		if (rc == 0 && res1 == 0) {
			c->allocated = false;
		}
	}
}

/* ---- Stage 1: Pure Read-Only Preflight (waffle_modem=1) --------------------------------------------- */

static bool
waffle_modem_run_preflight(void)
{
	bool mem_ok = waffle_modem_check_memory_map();
	uint64_t dtb_fsz = 0, fw_fsz = 0, dtb_span = 0, fw_span = 0;
	uint32_t dtb_segs = 0, fw_segs = 0;

	bool dtb_ok = waffle_modem_probe_mdt("modem_dtb.mdt",
	    WAFFLE_MPSS_DTB_MEM_PHYS, WAFFLE_MPSS_DTB_MEM_SIZE, &dtb_fsz, &dtb_segs, &dtb_span);
	bool fw_ok = waffle_modem_probe_mdt("modem.mdt",
	    WAFFLE_MPSS_FW_MEM_PHYS, WAFFLE_MPSS_FW_MEM_SIZE, &fw_fsz, &fw_segs, &fw_span);
	bool ipa_ok = annibale_fw_exists("ipa_fws.mdt");
	g_waffle_modem.fw_dtb_ok = dtb_ok;
	g_waffle_modem.fw_modem_ok = fw_ok;
	g_waffle_modem.fw_ipa_ok = ipa_ok;
	g_waffle_modem.fw_dtb_span = dtb_span;
	g_waffle_modem.fw_modem_span = fw_span;

	waffle_modem_probe_servreg_jsn();
	unsigned ok_parts = waffle_rmtfs_probe_all_parts();

	/* Read-only SMEM / SMP2P / GLINK / TCSR / IPCC snapshot (zero writes). */
	bool mapped_smem = false, mapped_ipcc = false, mapped_tcsr = false;
	if (smem_base == NULL) {
		smem_base = (volatile uint32_t *)ml_io_map_unmappable(
		    WAFFLE_MPSS_SMEM_PHYS, WAFFLE_MPSS_SMEM_SIZE, VM_WIMG_WCOMB);
		mapped_smem = (smem_base != NULL);
	}
	if (ipcc_base == 0) {
		ipcc_base = ml_io_map(WAFFLE_MPSS_IPCC_PHYS, WAFFLE_MPSS_IPCC_SIZE);
		mapped_ipcc = (ipcc_base != 0);
	}
	if (tcsr_lock_base == 0) {
		tcsr_lock_base = ml_io_map(WAFFLE_MPSS_TCSR_LOCK_PHYS, 0x1000u);
		mapped_tcsr = (tcsr_lock_base != 0);
	}

	uint32_t part_sz = 0, part_cl = 0;
	uint32_t part_off = smem_find_partition(SMEM_HOST_APPS, SMEM_HOST_MPSS, &part_sz, &part_cl);
	uint32_t s_ours_sz = 0, s_theirs_sz = 0, g_desc_sz = 0, g_oq_sz = 0, g_tq_sz = 0;
	uint32_t s_ours = smem_find_mpss_item(ITEM_SMP2P_MPSS_OURS, &s_ours_sz);
	uint32_t s_theirs = smem_find_mpss_item(ITEM_SMP2P_MPSS_THEIRS, &s_theirs_sz);
	uint32_t g_desc = smem_find_mpss_item(ITEM_GLINK_DESCRIPTOR, &g_desc_sz);
	uint32_t g_oq = smem_find_mpss_item(ITEM_GLINK_OUR_QUEUE, &g_oq_sz);
	uint32_t g_tq = smem_find_mpss_item(ITEM_GLINK_THEIR_QUEUE, &g_tq_sz);
	uint32_t smp2p_val = 0, smp2p_flags = 0;
	bool smp2p_present = false;
	if (s_theirs != 0 && s_theirs_sz >= sizeof(struct modem_smp2p_item)) {
		struct modem_smp2p_item item;
		smem_read_bytes(s_theirs, &item, sizeof(item));
		if (item.magic == SMP2P_MAGIC) {
			smp2p_flags = item.flags;
			for (unsigned i = 0; i < item.valid && i < 16u; i++) {
				if (strncmp(item.entry[i].name, "slave-kernel", 16) == 0) {
					smp2p_val = item.entry[i].value;
					smp2p_present = true;
				}
			}
		}
	}
	uint32_t ipcc_id = ipcc_base != 0 ? *(volatile uint32_t *)(ipcc_base + 0x00u) : 0u;
	uint32_t ipcc_ver = ipcc_base != 0 ? *(volatile uint32_t *)(ipcc_base + 0x04u) : 0u;
	uint32_t tcsr_owner = tcsr_lock_base != 0 ? *(volatile uint32_t *)tcsr_lock_base : 0u;
	g_waffle_modem.smem_part_ok = (part_off != 0 && part_sz >= 64u);

	uint64_t sup_dtb = 0, sup_fw = 0;
	int64_t rc_dtb = annibale_tz_pas_is_supported(WAFFLE_MPSS_DTB_PAS_ID, &sup_dtb);
	int64_t rc_fw = annibale_tz_pas_is_supported(WAFFLE_MPSS_FW_PAS_ID, &sup_fw);
	uint32_t a_cx = annibale_cmd_db_lookup("cx.lvl", NULL, NULL);
	uint32_t a_mss = annibale_cmd_db_lookup("mss.lvl", NULL, NULL);
	uint32_t a_ce0 = annibale_cmd_db_lookup("CE0", NULL, NULL);
	uint32_t a_sh0 = annibale_cmd_db_lookup("SH0", NULL, NULL);
	uint32_t a_mc0 = annibale_cmd_db_lookup("MC0", NULL, NULL);

	printf("annibale-modem: waffle preflight mem=%s fw=0x%llx/0x%llx dtb=0x%llx/0x%llx "
	    "dsm=(0x%llx/0x%llx, 0x%llx/0x%llx, 0x%llx/0x%llx)\n", mem_ok ? "ok" : "FAIL",
	    (unsigned long long)WAFFLE_MPSS_FW_MEM_PHYS, (unsigned long long)WAFFLE_MPSS_FW_MEM_SIZE,
	    (unsigned long long)WAFFLE_MPSS_DTB_MEM_PHYS, (unsigned long long)WAFFLE_MPSS_DTB_MEM_SIZE,
	    (unsigned long long)WAFFLE_MPSS_DSM1_MEM_PHYS, (unsigned long long)WAFFLE_MPSS_DSM1_MEM_SIZE,
	    (unsigned long long)WAFFLE_MPSS_DSM2_MEM_PHYS, (unsigned long long)WAFFLE_MPSS_DSM2_MEM_SIZE,
	    (unsigned long long)WAFFLE_MPSS_DSM3_MEM_PHYS, (unsigned long long)WAFFLE_MPSS_DSM3_MEM_SIZE);
	printf("annibale-modem: waffle preflight lowdma=%s rmtfs=0x%llx/0x%x memshare=0x%llx/0x%llx\n",
	    g_waffle_modem.lowdma_ok ? "ok" : "absent",
	    (unsigned long long)g_waffle_modem.lowdma_rmtfs_pa, RMTFS_SHARED_SIZE,
	    (unsigned long long)g_waffle_modem.lowdma_memshare_pa,
	    (unsigned long long)g_waffle_modem.lowdma_memshare_sz);
	printf("annibale-modem: waffle preflight FAT16 dtb=%d(sz=%llu segs=%u span=0x%llx) "
	    "modem=%d(sz=%llu segs=%u span=0x%llx) ipa=%d servreg_inst=%u\n",
	    dtb_ok ? 1 : 0, (unsigned long long)dtb_fsz, dtb_segs, (unsigned long long)dtb_span,
	    fw_ok ? 1 : 0, (unsigned long long)fw_fsz, fw_segs, (unsigned long long)fw_span,
	    ipa_ok ? 1 : 0, g_waffle_modem.servreg_modem_inst);
	printf("annibale-modem: waffle preflight SMEM part=(%#x,%#x,cl=%u) smp2p=(ours=%#x theirs=%#x "
	    "slave=%d val=%#x fl=%#x) glink=(%#x,%#x,%#x) ipcc=(%#x,%#x) tcsr=%#x\n",
	    part_off, part_sz, part_cl, s_ours, s_theirs, smp2p_present ? 1 : 0, smp2p_val, smp2p_flags,
	    g_desc, g_oq, g_tq, ipcc_id, ipcc_ver, tcsr_owner);
	printf("annibale-modem: waffle preflight PAS_IS_SUPPORTED dtb38=(%lld,%#llx) fw4=(%lld,%#llx) "
	    "cmd_db=(cx=%#x mss=%#x ce0=%#x sh0=%#x mc0=%#x)\n",
	    (long long)rc_dtb, (unsigned long long)sup_dtb, (long long)rc_fw, (unsigned long long)sup_fw,
	    a_cx, a_mss, a_ce0, a_sh0, a_mc0);

	if (mapped_smem && smem_base != NULL) {
		ml_io_unmap((vm_offset_t)smem_base, WAFFLE_MPSS_SMEM_SIZE);
		smem_base = NULL;
	}
	if (mapped_ipcc && ipcc_base != 0) {
		ml_io_unmap(ipcc_base, WAFFLE_MPSS_IPCC_SIZE);
		ipcc_base = 0;
	}
	if (mapped_tcsr && tcsr_lock_base != 0) {
		ml_io_unmap(tcsr_lock_base, 0x1000u);
		tcsr_lock_base = 0;
	}

	g_waffle_modem.preflight_done = true;
	g_waffle_modem.preflight_ok = mem_ok && g_waffle_modem.lowdma_ok && dtb_ok && fw_ok &&
	    ok_parts >= 3u && g_waffle_modem.smem_part_ok;
	waffle_modem_sync_sysctl();
	printf("annibale-modem: waffle stage-1 preflight complete: ok=%d mem=%d lowdma=%d fw_dtb=%d "
	    "fw_modem=%d rmtfs_parts=%u/4 smem_part=%d ufs_wr=%llu\n",
	    g_waffle_modem.preflight_ok ? 1 : 0, mem_ok ? 1 : 0, g_waffle_modem.lowdma_ok ? 1 : 0,
	    dtb_ok ? 1 : 0, fw_ok ? 1 : 0, ok_parts, g_waffle_modem.smem_part_ok ? 1 : 0,
	    (unsigned long long)g_waffle_modem.rmtfs_ro_ufs_wr_cnt);
	return g_waffle_modem.preflight_ok;
}

static void
waffle_modem_preflight_thread(__unused void *arg, __unused wait_result_t wres)
{
	uint8_t probe[RMTFS_SECTOR_SIZE];

	for (unsigned w = 0; w < 50u; w++) {
		if (annibale_ufs_part_read("modemst1", 0u, probe, sizeof(probe)) == 0 ||
		    annibale_fw_exists("modem.mdt")) {
			break;
		}
		modem_sleep_ms(100);
	}
	(void)waffle_modem_run_preflight();
	thread_terminate(current_thread());
}

/* ---- Stage 2: Read-Only RAM Shadow RMTFS + SM8650 PAS Bring-up -------------------------------------- */

static bool
waffle_modem_prepare_stage2(void)
{
	if (!waffle_modem_check_memory_map()) {
		printf("annibale-modem: waffle stage-2 aborted: SM8650 memory map invalid\n");
		return false;
	}
	waffle_modem_probe_servreg_jsn();
	(void)waffle_rmtfs_probe_all_parts();
	modem_dma_arena_init();
	(void)waffle_tz_ensure_unassign_page();

	/* Arm the 4 MiB shared RMTFS buffer (HYP_ASSIGN shared HLOS+MSA) BEFORE booting MPSS. */
	if (!rmtfs_ensure_shared_buf()) {
		printf("annibale-modem: waffle stage-2 aborted: RMTFS 4 MiB shared buffer unavailable\n");
		waffle_modem_sync_sysctl();
		return false;
	}
	unsigned preloaded = waffle_rmtfs_preload_all();
	g_waffle_modem.stage2_armed = true;
	waffle_modem_sync_sysctl();
	printf("annibale-modem: waffle RAM shadow RMTFS armed (rmtfs_pa=%#llx sz=%#x, parts=%u/4, "
	    "UFS writes STRICTLY FORBIDDEN)\n",
	    (unsigned long long)modem_dma_arena.rmtfs_pa, modem_dma_arena.rmtfs_sz, preloaded);
	return true;
}

static bool
waffle_modem_assign_dsm(void)
{
	for (unsigned i = 0; i < WAFFLE_MPSS_DSM_COUNT; i++) {
		if ((g_waffle_modem.dsm_assigned_mask & (1u << i)) != 0u) continue;
		uint64_t res1 = 0;
		int64_t rc = annibale_tz_assign_mem(g_waffle_mpss_dsm[i].phys,
		    g_waffle_mpss_dsm[i].size, MPSS_VMID_MSA, false, &res1);
		printf("annibale-modem: waffle HYP_ASSIGN(excl->MSA) %s(0x%llx/0x%llx)=(%lld,%#llx)\n",
		    g_waffle_mpss_dsm[i].name, (unsigned long long)g_waffle_mpss_dsm[i].phys,
		    (unsigned long long)g_waffle_mpss_dsm[i].size, (long long)rc, (unsigned long long)res1);
		if (rc != 0 || res1 != 0) {
			modem_log_tz_diag();
			waffle_modem_unassign_dsm_to_hlos();
			return false;
		}
		g_waffle_modem.dsm_assigned_mask |= (1u << i);
	}
	mpss_dsm_assigned = (g_waffle_modem.dsm_assigned_mask == WAFFLE_MPSS_DSM_ALL_MASK);
	waffle_modem_sync_sysctl();
	return mpss_dsm_assigned;
}

static bool waffle_pas_shutdown_active(bool send_aoss_off, bool allow_sleep);

static void
waffle_modem_abort_preauth(void)
{
	waffle_modem_unassign_dsm_to_hlos();
	(void)annibale_aoss_send_msg("{class: image, res: load_state, name: modem, val: off}");
	(void)mpss_drop_proxy_votes();
}

static void
waffle_modem_bringup_sequence(void)
{
	extern bool adreno8_init_done;
	extern bool annibale_adsp_is_hw_up(void);
	uint32_t gpu_arg = 0, aud_arg = 0, adsp_arg = 0;
	uint32_t dtb_pas = WAFFLE_MPSS_DTB_PAS_ID, fw_pas = WAFFLE_MPSS_FW_PAS_ID;

	(void)PE_parse_boot_argn("adreno8", &gpu_arg, sizeof(gpu_arg));
	(void)PE_parse_boot_argn("waffle_audio", &aud_arg, sizeof(aud_arg));
	(void)PE_parse_boot_argn("waffle_adsp", &adsp_arg, sizeof(adsp_arg));

	for (unsigned w = 0; gpu_arg != 0u && w < 120u && !adreno8_init_done && !mpss_stopping; w++)
		modem_sleep_ms(100);
	for (unsigned w = 0; w < 50u && !annibale_fw_exists("modem.mdt") && !mpss_stopping; w++)
		modem_sleep_ms(100);
	if (!annibale_fw_exists("modem.mdt") || !annibale_fw_exists("modem_dtb.mdt")) {
		printf("annibale-modem: waffle modem.mdt or modem_dtb.mdt not found on UFS FAT16 modem volume\n");
		return;
	}
	for (unsigned w = 0; (aud_arg == 1u || adsp_arg == 1u) && w < 80u &&
	    !annibale_adsp_is_hw_up() && !mpss_stopping; w++)
		modem_sleep_ms(100);
	if (os_atomic_load(&mpss_stopping, seq_cst)) return;

	lck_mtx_lock(&modem_lock);
	modem_status.state = MODEM_STATE_BOOTING;
	modem_sync_sysctls();
	lck_mtx_unlock(&modem_lock);

	mpss_pas_dtb_authed = mpss_pas_fw_authed = mpss_running = g_waffle_modem.shutdown_done = false;
	bool aoss_ok = annibale_aoss_send_msg("{class: image, res: load_state, name: modem, val: on}");
	uint32_t proxies = mpss_take_proxy_votes();
	printf("annibale-modem: waffle rails cx=%u mss=%u ce0=%u sh0=%u mc0=%u aoss=%u\n",
	    (proxies >> 0) & 1u, (proxies >> 1) & 1u, (proxies >> 2) & 1u,
	    (proxies >> 3) & 1u, (proxies >> 4) & 1u, aoss_ok ? 1u : 0u);

	uint64_t sup_dtb = 0, sup_fw = 0;
	int64_t rc_sup_dtb = annibale_tz_pas_is_supported(dtb_pas, &sup_dtb);
	int64_t rc_sup_fw = annibale_tz_pas_is_supported(fw_pas, &sup_fw);
	printf("annibale-modem: waffle PAS_IS_SUPPORTED pas%u=(%lld,%#llx) pas%u=(%lld,%#llx)\n",
	    dtb_pas, (long long)rc_sup_dtb, (unsigned long long)sup_dtb,
	    fw_pas, (long long)rc_sup_fw, (unsigned long long)sup_fw);

	smp2p_mpss_init_ours();
	mpss_glink_init_preboot();

	/* Assign all 3 SM8650 DSM regions (dsm1, dsm2, qlink_logging) exclusively to VMID_MSS_MSA. */
	if (!waffle_modem_assign_dsm()) {
		waffle_modem_abort_preauth();
		return;
	}
	/* Stage & authenticate modem_dtb.mdt (PAS 38 -> 0x9b000000, 512 KiB). */
	if (!modem_pas_stage("modem_dtb", WAFFLE_MPSS_DTB_PAS_ID, 0u,
	    WAFFLE_MPSS_DTB_MEM_PHYS, WAFFLE_MPSS_DTB_MEM_SIZE, &dtb_pas)) {
		printf("annibale-modem: waffle stage failed (modem_dtb)\n");
		waffle_modem_abort_preauth();
		return;
	}
	uint64_t dtb_res1 = 0;
	int64_t dtb_rc = modem_pas_auth(dtb_pas, &mpss_pas_dtb_authed, &dtb_res1);
	printf("annibale-modem: waffle PAS_AUTH_AND_RESET(modem_dtb, pas=%u) -> rc=%lld res1=%#llx\n",
	    dtb_pas, (long long)dtb_rc, (unsigned long long)dtb_res1);
	if (dtb_rc != 0 || dtb_res1 != 0 || !mpss_pas_dtb_authed) {
		modem_log_tz_diag();
		waffle_modem_abort_preauth();
		return;
	}
	g_waffle_modem.fw_dtb_ok = true;

	/* Stage & authenticate modem.mdt (PAS 4 -> 0x8bc00000, 244 MiB). */
	if (!modem_pas_stage("modem", WAFFLE_MPSS_FW_PAS_ID, 0u,
	    WAFFLE_MPSS_FW_MEM_PHYS, WAFFLE_MPSS_FW_MEM_SIZE, &fw_pas)) {
		printf("annibale-modem: waffle stage failed (modem); shutting down modem_dtb\n");
		(void)waffle_pas_shutdown_active(true, true);
		return;
	}
	uint32_t smp2p_prev = 0;
	(void)smp2p_mpss_read_slave(&smp2p_prev, NULL);
	uint64_t fw_res1 = 0;
	int64_t fw_rc = modem_pas_auth(fw_pas, &mpss_pas_fw_authed, &fw_res1);
	printf("annibale-modem: waffle PAS_AUTH_AND_RESET(modem, pas=%u) -> rc=%lld res1=%#llx\n",
	    fw_pas, (long long)fw_rc, (unsigned long long)fw_res1);

	bool mpss_ready = false, mpss_fatal = false;
	if (fw_rc == 0 && fw_res1 == 0 && mpss_pas_fw_authed) {
		bool saw_slave = false;
		uint32_t last_val = 0, last_flags = 0;

		g_waffle_modem.fw_modem_ok = true;
		for (unsigned ms = 0; ms < 8000u && !mpss_stopping; ms += 50u) {
			uint32_t val = 0, flags = 0;
			if (smp2p_mpss_read_slave(&val, &flags)) {
				if (!saw_slave || val != last_val || flags != last_flags) {
					printf("annibale-modem: waffle SMP2P slave-kernel val=%#x flags=%#x at %u ms\n",
					    val, flags, ms);
					saw_slave = true;
					last_val = val;
					last_flags = flags;
				}
				uint32_t rose = val & ~smp2p_prev;
				smp2p_prev = val;
				if ((rose & SMP2P_MPSS_FATAL) != 0u) {
					mpss_fatal = mpss_crashed = true;
					modem_log_crash_reason();
					break;
				}
				if ((rose & SMP2P_MPSS_READY) != 0u && (val & SMP2P_MPSS_FATAL) == 0u) {
					mpss_ready = mpss_running = true;
					printf("annibale-modem: waffle SM8650 MPSS SMP2P READY in %u ms\n", ms);
					break;
				}
			}
			modem_sleep_ms(50);
		}
		if (!mpss_ready && !mpss_fatal && !mpss_stopping) {
			printf("annibale-modem: waffle MPSS SMP2P READY timeout after 8000 ms (polling continues)\n");
		}
	} else {
		modem_log_tz_diag();
		modem_log_crash_reason();
		(void)waffle_pas_shutdown_active(true, true);
	}
	waffle_modem_sync_sysctl();
}

/* ---- Safe Shutdown & loader_return Quiesce ---------------------------------------------------------- */

static bool
waffle_pas_shutdown_active(bool send_aoss_off, bool allow_sleep)
{
	bool terminal = true, ok = true;

	if (!modem_pas_claim()) {
		return false;
	}
	if (!mpss_pas_fw_authed && !mpss_pas_dtb_authed) {
		waffle_modem_unassign_dsm_to_hlos();
		waffle_modem_unassign_shared_to_hlos();
		modem_pas_finish(true);
		waffle_modem_sync_sysctl();
		return true;
	}
	smp2p_mpss_set_stop();
	if (allow_sleep) {
		modem_sleep_ms(50);
	}
	if (mpss_pas_fw_authed) {
		unsigned max_tries = allow_sleep ? 10u : 1u;
		for (unsigned t = 0; t < max_tries; t++) {
			uint64_t res1 = 0;
			int64_t rc = annibale_tz_pas_shutdown(WAFFLE_MPSS_FW_PAS_ID, &res1, &terminal);
			printf("annibale-modem: waffle PAS_SHUTDOWN(modem, pas=%u, try=%u) -> rc=%lld res1=%#llx\n",
			    WAFFLE_MPSS_FW_PAS_ID, t + 1u, (long long)rc, (unsigned long long)res1);
			if (terminal && rc == 0 && res1 == 0) {
				mpss_pas_fw_authed = false;
				break;
			}
			if (!terminal || !allow_sleep || t + 1u == max_tries) {
				ok = false;
				break;
			}
			modem_sleep_ms(100);
		}
	}
	if (ok && mpss_pas_dtb_authed) {
		uint64_t res1 = 0;
		int64_t rc = annibale_tz_pas_shutdown(WAFFLE_MPSS_DTB_PAS_ID, &res1, &terminal);
		printf("annibale-modem: waffle PAS_SHUTDOWN(modem_dtb, pas=%u) -> rc=%lld res1=%#llx\n",
		    WAFFLE_MPSS_DTB_PAS_ID, (long long)rc, (unsigned long long)res1);
		if (terminal && rc == 0 && res1 == 0) {
			mpss_pas_dtb_authed = false;
		} else {
			ok = false;
		}
	}
	if (ok) {
		if (send_aoss_off) {
			(void)annibale_aoss_send_msg("{class: image, res: load_state, name: modem, val: off}");
			(void)mpss_drop_proxy_votes();
		}
		if (tcsr_lock_base != 0 && *(volatile uint32_t *)tcsr_lock_base == MPSS_SMEM_HWLOCK_OWNER) {
			mmio_wr(tcsr_lock_base, 0u);
		}
		waffle_modem_unassign_dsm_to_hlos();
		waffle_modem_unassign_shared_to_hlos();
		g_waffle_modem.shutdown_done = true;
	}
	modem_pas_finish(terminal);
	waffle_modem_sync_sysctl();
	return ok;
}

static void
waffle_modem_stop(void)
{
	if (g_waffle_modem.mode < 2u || os_atomic_xchg(&mpss_stopping, true, seq_cst)) {
		return;
	}
	annibale_ipa_modem_stop();
	if (os_atomic_load(&modem_pas_metadata, seq_cst) != MODEM_PAS_IDLE) {
		return;
	}
	if (!mpss_pas_fw_authed && !mpss_pas_dtb_authed) {
		waffle_modem_unassign_dsm_to_hlos();
		waffle_modem_unassign_shared_to_hlos();
		g_waffle_modem.shutdown_done = true;
		waffle_modem_sync_sysctl();
		return;
	}
	(void)waffle_pas_shutdown_active(true, true);
}

static bool
waffle_modem_return_quiesce(void)
{
	os_atomic_store(&mpss_stopping, true, seq_cst);
	if (g_waffle_modem.mode < 2u) {
		return true;
	}
	return waffle_pas_shutdown_active(false, false) && annibale_ipa_return_safe();
}

static void
waffle_modem_ssr_post_release(bool will_restart)
{
	waffle_modem_unassign_dsm_to_hlos();
	if (!will_restart) {
		waffle_modem_unassign_shared_to_hlos();
	}
	waffle_modem_sync_sysctl();
}

/* ---- Entrypoint on OnePlus 12 (waffle) -------------------------------------------------------------- */

static void
waffle_modem_init(void)
{
	uint32_t mode = 0, qteels = 0;
	thread_t th = THREAD_NULL;
	int major;

	(void)PE_parse_boot_argn("waffle_modem", &mode, sizeof(mode));
	(void)PE_parse_boot_argn("waffle_modem_qteels", &qteels, sizeof(qteels));
	g_waffle_modem.mode = mode;
	g_waffle_modem.qteels_enabled = (qteels == 1u);
	waffle_modem_sync_sysctl();

	if (mode == 0u) {
		printf("annibale-modem: waffle SM8650 MPSS disabled (pass waffle_modem=1 preflight or waffle_modem=2 full)\n");
		return;
	}
	if (mode == 1u) {
		printf("annibale-modem: waffle SM8650 MPSS stage-1 read-only preflight starting (UFS writes forbidden)\n");
		if (kernel_thread_start(waffle_modem_preflight_thread, NULL, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
		}
		return;
	}

	g_waffle_modem.mode = 2u;
	modem_boot_arg = 3u;
	uint32_t waffle_bb = 0, waffle_ipa = 0;
	if (PE_parse_boot_argn("waffle_bb", &waffle_bb, sizeof(waffle_bb)) && waffle_bb == 1u) {
		modem_bb_arg = 1u;
	}
	(void)PE_parse_boot_argn("waffle_ipa", &waffle_ipa, sizeof(waffle_ipa));
	/* Default modem_no_wds=1 on waffle unless waffle_bb=1, waffle_ipa=2, or explicit modem_no_wds=0. */
	modem_no_wds_arg = (modem_bb_arg == 0u && waffle_ipa < 2u) ? 1u : 0u;
	static const struct { const char *key; uint32_t *dst; } u32_args[] = {
		{ "modem_no_wds", &modem_no_wds_arg }, { "modem_nas_subscription", &nas_subscription_arg },
		{ "modem_nas_system_info", &modem_nas_system_info_arg }, { "modem_nas_usage", &modem_nas_usage_arg },
		{ "mpss_diag", &modem_mpss_discovery_arg }, { "modem_nas_trace", &modem_nas_trace_arg },
		{ "modem_pin_verify", &modem_pin_verify_arg }, { "modem_enroll", &modem_enroll_arg },
		{ "modem_uim_config", &modem_uim_config_arg }, { "modem_uim_extended", &modem_uim_extended_arg },
		{ "modem_loc_probe", &modem_loc_probe_arg }, { "modem_wds_manual", &modem_wds_manual_arg },
	};
	for (unsigned i = 0; i < sizeof(u32_args) / sizeof(u32_args[0]); i++) {
		(void)PE_parse_boot_argn(u32_args[i].key, u32_args[i].dst, sizeof(uint32_t));
	}
	if (modem_wds_manual_arg == 1u && modem_no_wds_arg != 1u && modem_bb_arg == 0u) {
		for (unsigned i = 0; i < MODEM_WDS_PDP_COUNT; i++) wds_pdp[i].wanted = false;
		wds_refresh = WDS_REFRESH_UIM;
	}

	major = cdevsw_add(-1, &modem_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL,
	    0666, "annibale-modem") == NULL) {
		printf("annibale-modem: waffle failed to create /dev/annibale-modem\n");
	}
	modem_sync_sysctls();
	waffle_modem_sync_sysctl();

	if (modem_bb_arg != 0u) {
		annibale_bb_start();
	}
	if (kernel_thread_start(modem_worker_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
	printf("annibale-modem: waffle SM8650 initialized (remoteproc-mss@04080000, dtb=0x%llx, "
	    "mpss=0x%llx, waffle_modem=2, UFS=read-only)\n",
	    (unsigned long long)WAFFLE_MPSS_DTB_MEM_PHYS,
	    (unsigned long long)WAFFLE_MPSS_FW_MEM_PHYS);
}

#endif /* _ANNIBALE_WAFFLE_MODEM_INC_ */
