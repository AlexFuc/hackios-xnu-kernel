#ifndef _ANNIBALE_IPA_BRINGUP_INC_
#define _ANNIBALE_IPA_BRINGUP_INC_

/*
 * IPA/GSI data-path bring-up sequencer.
 *
 * Order matches the K90 stock vendor boot sequence and P13 pre-power checklist: ICC and IP0 votes,
 * AP + uC SMMU stream mapping (0x4a0, 0x4a2), IPA firmware (PAS 15) into ipa_gsi_region, MMIO/EE0
 * verification, core/SRAM + GSI event/cmd prep, APPS_CMD_PROD immediate table init + Q6 SMEM 497 +
 * early WAN endpoint/GSI setup, IPA QMI 0x31 handshake with MPSS, then DPM Open Port 0x2f and final
 * READY activation.
 */

enum ipa_bringup_stage {
	IPA_BRINGUP_IDLE = 0,
	IPA_BRINGUP_PREFLIGHT,
	IPA_BRINGUP_POWER,
	IPA_BRINGUP_SMMU,
	IPA_BRINGUP_PAS,
	IPA_BRINGUP_MMIO,
	IPA_BRINGUP_GSI,
	IPA_BRINGUP_IMM,
	IPA_BRINGUP_QMI,
	IPA_BRINGUP_DPM,
	IPA_BRINGUP_HALTED,
	IPA_BRINGUP_READY,
	IPA_BRINGUP_FAILED,
};

/* Granular single-action verification caps (coarse caps 1=MMIO, 2=DPM, 0/3=READY remain valid). */
#define IPA_STAGE_CAP_POWER     11u
#define IPA_STAGE_CAP_SMMU      12u
#define IPA_STAGE_CAP_PAS       13u
#define IPA_STAGE_CAP_MMIO      14u
#define IPA_STAGE_CAP_GSI       15u     /* core/SRAM init + GSI evt0/cmd12 alloc (no doorbell) */
#define IPA_STAGE_CAP_DPM       16u
#define IPA_STAGE_CAP_QMI       17u
#define IPA_STAGE_CAP_IMM       18u     /* APPS_CMD_PROD imm cmds + SMEM 497 + WAN GSI start */

/* Reason a preflight or stage stopped; recorded for the handoff, not guessed around. */
enum ipa_bringup_stop {
	IPA_STOP_NONE = 0,
	IPA_STOP_IP0_UNRESOLVED,        /* IP0 CMD_DB entry absent or not a BCM */
	IPA_STOP_IP0_QUANTIZE,          /* IP0 quantization unit zero / 120 MHz not representable */
	IPA_STOP_SMMU_SID,              /* AP/uC SIDs 0x4a0/0x4a2 lack owned SMR/context mapping */
	IPA_STOP_GSI_EE,                /* AP EE GSI state/capacity not confirmed */
	IPA_STOP_POWER,                 /* interconnect or IP0 vote not completed */
	IPA_STOP_PAS,                   /* ipa_fws PAS 15 staging or authentication failed */
	IPA_STOP_MMIO,                  /* IPA 0x03f40000 SRAM or GSI EE0 0x03e29000 check failed */
	IPA_STOP_GSI_ALLOC,             /* core/SRAM init or event ring / cmd channel alloc failed */
	IPA_STOP_GSI_IMM,               /* APPS_CMD_PROD imm cmds / SMEM 497 / WAN channels failed */
	IPA_STOP_DPM,                   /* DPM Open Port refused or timed out */
	IPA_STOP_QMI,                   /* IPA QMI 0x31 handshake refused or timed out */
	IPA_STOP_ENDPOINTS,             /* WAN endpoint configuration unavailable or failed */
	IPA_STOP_STAGE_CAP,             /* halted cleanly at requested ipa_stage verification gate */
};

struct ipa_bringup {
	enum ipa_bringup_stage stage;
	enum ipa_bringup_stage resume_stage;
	enum ipa_bringup_stop stop;
	uint8_t max_stage;              /* 0/3: READY; 1: MMIO; 2: QMI; 11..18: sub-stage gates */
	bool power_acquired;
	bool smmu_mapped;
	bool pas_loaded;
	bool mmio_verified;
	bool gsi_ready;
	bool imm_ready;
	bool dpm_opened;
	bool qmi_ready;
};

static inline unsigned
ipa_stage_cap_rank(uint8_t cap)
{
	switch (cap) {
	case IPA_STAGE_CAP_POWER:
		return 1u;
	case IPA_STAGE_CAP_SMMU:
		return 2u;
	case IPA_STAGE_CAP_PAS:
		return 3u;
	case 1u:
	case IPA_STAGE_CAP_MMIO:
		return 4u;
	case IPA_STAGE_CAP_GSI:
		return 5u;
	case IPA_STAGE_CAP_IMM:
		return 6u;
	case IPA_STAGE_CAP_QMI:
		return 7u;
	case 2u:
	case IPA_STAGE_CAP_DPM:
		return 8u;
	case 0u:
	case 3u:
		return 9u;
	default:
		return 0u;
	}
}

static inline unsigned
ipa_bringup_stage_rank(enum ipa_bringup_stage stage)
{
	switch (stage) {
	case IPA_BRINGUP_POWER:
		return 1u;
	case IPA_BRINGUP_SMMU:
		return 2u;
	case IPA_BRINGUP_PAS:
		return 3u;
	case IPA_BRINGUP_MMIO:
		return 4u;
	case IPA_BRINGUP_GSI:
		return 5u;
	case IPA_BRINGUP_IMM:
		return 6u;
	case IPA_BRINGUP_QMI:
		return 7u;
	case IPA_BRINGUP_DPM:
		return 8u;
	default:
		return 9u;
	}
}

static inline int
ipa_bringup_set_cap(struct ipa_bringup *b, uint8_t cap)
{
	unsigned rank = ipa_stage_cap_rank(cap);
	if (b == NULL || rank == 0u) {
		return EINVAL;
	}
	b->max_stage = cap;
	if (b->stage == IPA_BRINGUP_HALTED && b->resume_stage != IPA_BRINGUP_IDLE &&
	    rank >= ipa_bringup_stage_rank(b->resume_stage)) {
		b->stop = IPA_STOP_NONE;
		b->stage = b->resume_stage;
		b->resume_stage = IPA_BRINGUP_IDLE;
	}
	return 0;
}

static inline int
ipa_bringup_advance(struct ipa_bringup *b, unsigned done_rank, enum ipa_bringup_stage next)
{
	unsigned cap_rank = ipa_stage_cap_rank(b->max_stage);
	if (cap_rank != 0u && cap_rank <= done_rank) {
		b->resume_stage = next;
		b->stop = IPA_STOP_STAGE_CAP;
		b->stage = IPA_BRINGUP_HALTED;
		return 0;
	}
	b->stage = next;
	return 0;
}

/* IP0's CMD_DB unit is in kHz. Fail closed instead of silently changing the requested operating point. */
static inline uint32_t
ipa_ip0_vote(uint32_t addr, const uint8_t *aux, uint32_t len)
{
	if (((addr >> 16) & 7u) != 5u || aux == NULL || len != 8u) {
		return 0;
	}
	uint32_t khz = (uint32_t)aux[0] | ((uint32_t)aux[1] << 8) |
	    ((uint32_t)aux[2] << 16) | ((uint32_t)aux[3] << 24);
	uint32_t vote = khz != 0 ? 120000u / khz : 0;
	return vote <= 0x3fffu ? vote : 0;
}

/* Preflight inputs gathered at runtime; a false here stops before any power is committed. */
struct ipa_bringup_preflight {
	bool ip0_present;
	bool ip0_bcm;
	bool ip0_quantize_ok;
	bool smmu_sid_owned;
	bool gsi_ee_confirmed;
	bool endpoints_valid;
};

static int
ipa_bringup_preflight(struct ipa_bringup *b, const struct ipa_bringup_preflight *p)
{
	if (!p->ip0_present || !p->ip0_bcm) {
		b->stop = IPA_STOP_IP0_UNRESOLVED;
		return EIO;
	}
	if (!p->ip0_quantize_ok) {
		b->stop = IPA_STOP_IP0_QUANTIZE;
		return EIO;
	}
	if (!p->smmu_sid_owned) {
		b->stop = IPA_STOP_SMMU_SID;
		return EIO;
	}
	if (!p->gsi_ee_confirmed) {
		b->stop = IPA_STOP_GSI_EE;
		return EIO;
	}
	if (!p->endpoints_valid) {
		b->stop = IPA_STOP_ENDPOINTS;
		return ENOTSUP;
	}
	return 0;
}

/*
 * Advance one stage. The hardware actions are injected so the sequencing and gating are testable on
 * the host; on device they are the RPMh ICC vote, the apps_smmu S1 bypass, annibale_load_mdt_image()
 * for ipa_fws, the GSI register transport, and the DPM client. A stage that fails leaves the sequence
 * at IPA_BRINGUP_FAILED with the stop reason; earlier acquired resources are retained for teardown.
 */
struct ipa_bringup_ops {
	int (*power_acquire)(void);
	int (*smmu_map)(void);
	int (*pas_load)(void);
	int (*mmio_verify)(void);
	int (*gsi_setup)(void);
	int (*imm_setup)(void);
	int (*dpm_open)(void);
	int (*qmi_handshake)(void);
	int (*endpoint_setup)(void);
};

static int
ipa_bringup_step(struct ipa_bringup *b, const struct ipa_bringup_ops *ops,
    const struct ipa_bringup_preflight *p)
{
	int rc;

	switch (b->stage) {
	case IPA_BRINGUP_IDLE:
		b->stage = IPA_BRINGUP_PREFLIGHT;
		rc = ipa_bringup_preflight(b, p);
		if (rc != 0) {
			b->stage = IPA_BRINGUP_FAILED;
			return rc;
		}
		b->stage = IPA_BRINGUP_POWER;
		return 0;
	case IPA_BRINGUP_POWER:
		rc = ops->power_acquire();
		if (rc != 0) {
			b->stop = IPA_STOP_POWER;
			b->stage = IPA_BRINGUP_FAILED;
			return rc;
		}
		b->power_acquired = true;
		return ipa_bringup_advance(b, 1u, IPA_BRINGUP_SMMU);
	case IPA_BRINGUP_SMMU:
		rc = ops->smmu_map();
		if (rc != 0) {
			b->stop = IPA_STOP_SMMU_SID;
			b->stage = IPA_BRINGUP_FAILED;
			return rc;
		}
		b->smmu_mapped = true;
		return ipa_bringup_advance(b, 2u, IPA_BRINGUP_PAS);
	case IPA_BRINGUP_PAS:
		rc = ops->pas_load();
		if (rc != 0) {
			b->stop = IPA_STOP_PAS;
			b->stage = IPA_BRINGUP_FAILED;
			return rc;
		}
		b->pas_loaded = true;
		return ipa_bringup_advance(b, 3u, IPA_BRINGUP_MMIO);
	case IPA_BRINGUP_MMIO:
		if (ops->mmio_verify != NULL) {
			rc = ops->mmio_verify();
			if (rc != 0) {
				b->stop = IPA_STOP_MMIO;
				b->stage = IPA_BRINGUP_FAILED;
				return rc;
			}
		}
		b->mmio_verified = true;
		return ipa_bringup_advance(b, 4u, IPA_BRINGUP_GSI);
	case IPA_BRINGUP_GSI:
		rc = ops->gsi_setup();
		if (rc != 0) {
			b->stop = IPA_STOP_GSI_ALLOC;
			b->stage = IPA_BRINGUP_FAILED;
			return rc;
		}
		b->gsi_ready = true;
		return ipa_bringup_advance(b, 5u, IPA_BRINGUP_IMM);
	case IPA_BRINGUP_IMM:
		if (ops->imm_setup != NULL) {
			rc = ops->imm_setup();
			if (rc != 0) {
				b->stop = IPA_STOP_GSI_IMM;
				b->stage = IPA_BRINGUP_FAILED;
				return rc;
			}
		}
		b->imm_ready = true;
		return ipa_bringup_advance(b, 6u, IPA_BRINGUP_QMI);
	case IPA_BRINGUP_QMI:
		if (ops->qmi_handshake != NULL) {
			rc = ops->qmi_handshake();
			if (rc == EINPROGRESS) {
				return rc;
			}
			if (rc != 0) {
				b->stop = IPA_STOP_QMI;
				b->stage = IPA_BRINGUP_FAILED;
				return rc;
			}
		}
		b->qmi_ready = true;
		return ipa_bringup_advance(b, 7u, IPA_BRINGUP_DPM);
	case IPA_BRINGUP_DPM:
		if (!b->dpm_opened) {
			rc = ops->dpm_open();
			if (rc == EINPROGRESS) {
				return rc;
			}
			if (rc != 0) {
				b->stop = IPA_STOP_DPM;
				b->stage = IPA_BRINGUP_FAILED;
				return rc;
			}
			b->dpm_opened = true;
		}
		if (ipa_stage_cap_rank(b->max_stage) <= 8u) {
			return ipa_bringup_advance(b, 8u, IPA_BRINGUP_DPM);
		}
		rc = ops->endpoint_setup();
		if (rc != 0) {
			b->stop = IPA_STOP_ENDPOINTS;
			b->stage = IPA_BRINGUP_FAILED;
			return rc;
		}
		b->stage = IPA_BRINGUP_READY;
		return 0;
	default:
		return 0;
	}
}

#endif /* _ANNIBALE_IPA_BRINGUP_INC_ */
