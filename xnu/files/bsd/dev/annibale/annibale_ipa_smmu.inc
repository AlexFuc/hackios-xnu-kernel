#ifndef _ANNIBALE_IPA_SMMU_INC_
#define _ANNIBALE_IPA_SMMU_INC_

/*
 * IPA AP (0x4a0) and uC (0x4a2) stream IDs apps SMMU stage-1 bypass mapping. Route writes share
 * apps_smmu with audio/camera/iris/PCIe, so selection and programming use the shared route mutex
 * and skip camera-retained context banks.
 *
 * GR1 starts one SMMU page from the base, as in the camera and FastRPC drivers.
 * The context bank register block starts at (pages + bank) * page_size.
 */

#define IPA_SMMU_PHYS           0x15000000ULL
#define IPA_SMMU_SIZE           0x00100000ULL
#define IPA_SMMU_IDR0           0x020u
#define IPA_SMMU_IDR1           0x024u
#define IPA_SMMU_GFSR           0x048u
#define IPA_SMMU_GFSYNR0        0x050u
#define IPA_SMMU_GFSYNR1        0x054u
#define IPA_SMMU_CB_FSR         0x058u
#define IPA_SMMU_SMR(n)         (0x800u + 4u * (n))
#define IPA_SMMU_S2CR(n)        (0xc00u + 4u * (n))
#define IPA_SMMU_CBAR(gr1, n)   ((gr1) + 4u * (n))
#define IPA_SMMU_CBA2R(gr1, n)  ((gr1) + 0x800u + 4u * (n))
#define IPA_SMMU_SMR_VALID      (1u << 31)
#define IPA_SMMU_S2CR_TYPE      (3u << 16)
#define IPA_SMMU_CBAR_VMID      0xffu
#define IPA_SMMU_CBAR_S1_BYPASS 0x10000u
#define IPA_SMMU_AP_SID         0x4a0u
#define IPA_SMMU_UC_SID         0x4a2u

struct ipa_smmu_ops {
	void (*lock)(void);
	void (*unlock)(void);
	bool (*bank_retained)(uint32_t bank);
	uint32_t (*rd)(uint32_t off);
	void (*wr)(uint32_t off, uint32_t val);
};

struct ipa_smmu_map {
	unsigned slot;
	unsigned bank;
	bool already_matched;
};

/*
 * Select a valid SMR slot and non-retained stage-1 context bank for sid while ops->lock() is held.
 * Optional excl_slot / excl_bank (~0u when unused) reserve resources already chosen for a companion
 * stream during a paired read-only preflight probe. Performs no register writes.
 */
static int
ipa_smmu_select_locked(const struct ipa_smmu_ops *ops, uint16_t sid, unsigned excl_slot,
    unsigned excl_bank, uint32_t *pg_size_out, uint32_t *pages_out, uint32_t *first_s1_out,
    uint64_t used_banks_out[2], struct ipa_smmu_map *out)
{
	uint32_t idr0 = ops->rd(IPA_SMMU_IDR0);
	uint32_t idr1 = ops->rd(IPA_SMMU_IDR1);
	uint32_t count = idr0 & 0xffu;
	if (count > 128u) {
		count = 128u;
	}
	uint32_t banks = idr1 & 0xffu;
	uint32_t first_s1 = (idr1 >> 16) & 0xffu;
	uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
	uint32_t pg_size = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
	if (count == 0 || banks < 2 || banks > 128u || first_s1 >= banks ||
	    (pages + banks) * pg_size > IPA_SMMU_SIZE) {
		return EBUSY;
	}

	uint64_t used_banks[2] = { 0, 0 };
	if (excl_bank < 128u) {
		used_banks[excl_bank >> 6] |= 1ULL << (excl_bank & 63u);
	}
	unsigned slot = ~0u;
	unsigned matched_bank = ~0u;
	bool already = false;
	for (uint32_t i = 0; i < count; i++) {
		uint32_t smr = ops->rd(IPA_SMMU_SMR(i));
		uint32_t s2cr = ops->rd(IPA_SMMU_S2CR(i));
		uint32_t mask = (smr >> 16) & 0x7fffu;
		if (!(smr & IPA_SMMU_SMR_VALID)) {
			if (slot == ~0u && i != excl_slot) {
				slot = i;
			}
			continue;
		}
		uint32_t b = s2cr & 0xffu;
		if (b < 128u) {
			used_banks[b >> 6] |= 1ULL << (b & 63u);
		}
		if (((smr ^ sid) & 0xffffu & ~mask) == 0) {
			if (already || mask != 0 || (s2cr & IPA_SMMU_S2CR_TYPE) != 0) {
				return EBUSY;
			}
			slot = i;
			matched_bank = b;
			already = true;
		}
	}
	if (slot == ~0u) {
		return EBUSY;
	}

	/* Unreferenced banks can still hold firmware or another driver's configuration. */
	unsigned bank = ~0u;
	if (already) {
		bank = matched_bank;
	} else {
		for (uint32_t b = banks - 1u; b >= 2u && b >= first_s1; b--) {
			if (ops->bank_retained != NULL && ops->bank_retained(b)) {
				continue;
			}
			if ((used_banks[b >> 6] & (1ULL << (b & 63u))) != 0 ||
			    ops->rd(IPA_SMMU_CBAR(pg_size, b)) != 0 ||
			    ops->rd(IPA_SMMU_CBA2R(pg_size, b)) != 0) {
				continue;
			}
			bank = b;
			break;
		}
	}
	if (bank >= banks || bank < first_s1) {
		return EBUSY;
	}
	if (pg_size_out != NULL) {
		*pg_size_out = pg_size;
	}
	if (pages_out != NULL) {
		*pages_out = pages;
	}
	if (first_s1_out != NULL) {
		*first_s1_out = first_s1;
	}
	if (used_banks_out != NULL) {
		used_banks_out[0] = used_banks[0];
		used_banks_out[1] = used_banks[1];
	}
	*out = (struct ipa_smmu_map){ .slot = slot, .bank = bank, .already_matched = already };
	return 0;
}

static inline int
ipa_smmu_verify_matched_locked(const struct ipa_smmu_ops *ops, uint32_t pg_size, uint32_t pages,
    unsigned bank)
{
	uint32_t cbar = ops->rd(IPA_SMMU_CBAR(pg_size, bank));
	uint32_t cba2r = ops->rd(IPA_SMMU_CBA2R(pg_size, bank));
	uint32_t cb = (pages + bank) * pg_size;
	if ((cbar & ~IPA_SMMU_CBAR_VMID) != IPA_SMMU_CBAR_S1_BYPASS ||
	    cba2r != 1u || (ops->rd(cb) & 1u) != 0) {
		return EIO;
	}
	return 0;
}

/*
 * Read-only preflight probe for sid under the shared apps_smmu route mutex. Confirms either an
 * existing clean S1_BYPASS context bank or a free SMR + free non-retained S1 bank without writing.
 */
static inline int
ipa_smmu_probe_sid(const struct ipa_smmu_ops *ops, uint16_t sid, struct ipa_smmu_map *out)
{
	struct ipa_smmu_map m;
	uint32_t pg_size = 0, pages = 0;

	if (ops == NULL || ops->rd == NULL || ops->lock == NULL || ops->unlock == NULL) {
		return EINVAL;
	}
	ops->lock();
	int rc = ipa_smmu_select_locked(ops, sid, ~0u, ~0u, &pg_size, &pages, NULL, NULL, &m);
	if (rc == 0 && m.already_matched) {
		rc = ipa_smmu_verify_matched_locked(ops, pg_size, pages, m.bank);
	}
	ops->unlock();
	if (rc == 0 && out != NULL) {
		*out = m;
	}
	return rc;
}

/*
 * Read-only preflight probe for two distinct stream IDs (AP 0x4a0 and uC 0x4a2) in one critical
 * section, ensuring unmapped streams reserve distinct SMR slots and distinct non-retained S1 banks.
 */
static inline int
ipa_smmu_probe_pair(const struct ipa_smmu_ops *ops, uint16_t sid_a, uint16_t sid_b,
    struct ipa_smmu_map *out_a, struct ipa_smmu_map *out_b)
{
	struct ipa_smmu_map ma, mb;
	uint32_t pg_size = 0, pages = 0;

	if (ops == NULL || ops->rd == NULL || ops->lock == NULL || ops->unlock == NULL ||
	    sid_a == sid_b) {
		return EINVAL;
	}
	ops->lock();
	int rc = ipa_smmu_select_locked(ops, sid_a, ~0u, ~0u, &pg_size, &pages, NULL, NULL, &ma);
	if (rc == 0 && ma.already_matched) {
		rc = ipa_smmu_verify_matched_locked(ops, pg_size, pages, ma.bank);
	}
	if (rc == 0) {
		rc = ipa_smmu_select_locked(ops, sid_b, ma.slot, ma.bank,
		    &pg_size, &pages, NULL, NULL, &mb);
		if (rc == 0 && mb.already_matched) {
			rc = ipa_smmu_verify_matched_locked(ops, pg_size, pages, mb.bank);
		}
	}
	ops->unlock();
	if (rc == 0) {
		if (out_a != NULL) {
			*out_a = ma;
		}
		if (out_b != NULL) {
			*out_b = mb;
		}
	}
	return rc;
}

static int
ipa_smmu_map_sid_locked(const struct ipa_smmu_ops *ops, uint16_t sid, struct ipa_smmu_map *out)
{
	struct ipa_smmu_map m;
	uint64_t used_banks[2] = { 0, 0 };
	uint32_t pg_size = 0, pages = 0, first_s1 = 0;

	int rc = ipa_smmu_select_locked(ops, sid, ~0u, ~0u, &pg_size, &pages, &first_s1,
	    used_banks, &m);
	if (rc != 0) {
		return rc;
	}
	if (m.already_matched) {
		rc = ipa_smmu_verify_matched_locked(ops, pg_size, pages, m.bank);
		if (rc == 0) {
			*out = m;
		}
		return rc;
	}

	for (uint32_t b = m.bank; b >= 2u && b >= first_s1; b--) {
		if (b != m.bank) {
			if ((ops->bank_retained != NULL && ops->bank_retained(b)) ||
			    (used_banks[b >> 6] & (1ULL << (b & 63u))) != 0 ||
			    ops->rd(IPA_SMMU_CBAR(pg_size, b)) != 0 ||
			    ops->rd(IPA_SMMU_CBA2R(pg_size, b)) != 0) {
				continue;
			}
		}
		uint32_t cbar_off = IPA_SMMU_CBAR(pg_size, b);
		uint32_t cba2r_off = IPA_SMMU_CBA2R(pg_size, b);
		uint32_t cb = (pages + b) * pg_size;
		/* Gunyah assigns the S1 VMID on CBAR write; context pages fault without a VMID. */
		ops->wr(cbar_off, IPA_SMMU_CBAR_S1_BYPASS);
		if ((ops->rd(cbar_off) & ~IPA_SMMU_CBAR_VMID) != IPA_SMMU_CBAR_S1_BYPASS) {
			continue;
		}
		ops->wr(cba2r_off, 1u);
		if (ops->rd(cba2r_off) != 1u || (ops->rd(cb) & 1u) != 0) {
			continue;
		}
		uint32_t smr_val = IPA_SMMU_SMR_VALID | sid;
		ops->wr(cb, 0u);
		ops->wr(IPA_SMMU_S2CR(m.slot), b);
		ops->wr(IPA_SMMU_SMR(m.slot), smr_val);
		if (ops->rd(IPA_SMMU_SMR(m.slot)) != smr_val) {
			return EIO;
		}
		m.bank = b;
		*out = m;
		return 0;
	}
	return EIO;
}

/*
 * Map one stream ID to a stage-1 bypass context bank. Writes CBAR first on each candidate bank
 * and skips banks where Gunyah rejects Stage-1 before touching CBA2R or the context page. Returns 0
 * on success (out filled), EINVAL on bad ops, EBUSY on conflicts or missing resources, EIO on failed
 * bank readback.
 */
static inline int
ipa_smmu_map_sid(const struct ipa_smmu_ops *ops, uint16_t sid, struct ipa_smmu_map *out)
{
	if (ops == NULL || ops->rd == NULL || ops->wr == NULL || ops->lock == NULL ||
	    ops->unlock == NULL || out == NULL) {
		return EINVAL;
	}
	ops->lock();
	int rc = ipa_smmu_map_sid_locked(ops, sid, out);
	ops->unlock();
	return rc;
}

/*
 * Map two distinct stream IDs (AP 0x4a0 and uC 0x4a2) to stage-1 bypass context banks under one
 * apps_smmu route lock hold.
 */
static inline int
ipa_smmu_map_pair(const struct ipa_smmu_ops *ops, uint16_t sid_a, uint16_t sid_b,
    struct ipa_smmu_map *out_a, struct ipa_smmu_map *out_b)
{
	struct ipa_smmu_map ma, mb;

	if (ops == NULL || ops->rd == NULL || ops->wr == NULL || ops->lock == NULL ||
	    ops->unlock == NULL || out_a == NULL || out_b == NULL || sid_a == sid_b) {
		return EINVAL;
	}
	ops->lock();
	int rc = ipa_smmu_map_sid_locked(ops, sid_a, &ma);
	if (rc == 0) {
		rc = ipa_smmu_map_sid_locked(ops, sid_b, &mb);
	}
	ops->unlock();
	if (rc == 0) {
		*out_a = ma;
		*out_b = mb;
	}
	return rc;
}

static inline void
ipa_smmu_read_faults(const struct ipa_smmu_ops *ops, unsigned bank, uint32_t out[4])
{
	if (out == NULL) {
		return;
	}
	out[0] = out[1] = out[2] = out[3] = 0u;
	if (ops == NULL || ops->rd == NULL || ops->lock == NULL || ops->unlock == NULL) {
		return;
	}
	ops->lock();
	out[0] = ops->rd(IPA_SMMU_GFSR);
	out[1] = ops->rd(IPA_SMMU_GFSYNR0);
	out[2] = ops->rd(IPA_SMMU_GFSYNR1);
	uint32_t idr1 = ops->rd(IPA_SMMU_IDR1);
	uint32_t banks = idr1 & 0xffu;
	uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
	uint32_t pg_size = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
	if (bank < banks && (pages + banks) * pg_size <= IPA_SMMU_SIZE) {
		out[3] = ops->rd((pages + bank) * pg_size + IPA_SMMU_CB_FSR);
	}
	ops->unlock();
}

#endif /* _ANNIBALE_IPA_SMMU_INC_ */
