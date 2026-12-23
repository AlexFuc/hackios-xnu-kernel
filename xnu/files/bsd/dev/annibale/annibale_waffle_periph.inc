/*
 * OnePlus 12 (waffle, SM8650 "pineapple") L2 peripheral read-only survey and extended sensor
 * sysctls.
 *
 * Included by annibale_sensors.c after annibale_sensors_ssc.inc.
 *
 * Everything hardware-facing here is strictly READ-ONLY and boot-arg gated (waffle_periph=N,
 * default 0 = disabled) so zero MMIO is touched unless explicitly requested:
 *   waffle_periph=1  full read-only survey: NFC SN220T TLMM GPIOs + GCC QUP1 status,
 *                    PM8550 flash_led@ee00 (PPID 0x1ee) SPMI arbiter ownership,
 *                    USB DWC3 (0x0a60c000) GSNPSID/GCTL/GSTS/DCFG/DCTL/DSTS/GEVNT0,
 *                    and GNSS QMI LOC (0x10) L3 readiness summary.
 *   waffle_periph=2  same survey without mapping USB DWC3 MMIO (safe for standalone battery boot).
 *
 * No register is ever written: loader USB fastboot, charging, NFC eSE/StrongBox, and PMIC rails
 * remain completely untouched.
 */

#define WPERIPH_TLMM_PHYS               0x0f100000UL    /* SM8650 TLMM GPIO tile (stride 0x1000) */
#define WPERIPH_TLMM_SIZE               0x00150000UL
#define WPERIPH_GCC_PHYS                0x00100000UL    /* SM8650 GCC */
#define WPERIPH_GCC_SIZE                0x00060000UL
#define WPERIPH_GCC_QUP1_VOTE           0x52008UL       /* bit22 = qupv3_wrap1_s0, bits18..21 = bus */
#define WPERIPH_GCC_QUP1_M_AHB_CBCR     0x2313cUL       /* bit31 = CLK_OFF */
#define WPERIPH_GCC_QUP1_S_AHB_CBCR     0x23140UL
#define WPERIPH_GCC_USB30_GDSCR         0x39004UL       /* bit31 = PWR_ON (gcc-sm8650.c usb30_prim_gdsc) */
#define WPERIPH_GCC_USB30_CFG_GDSCR     0x39008UL       /* bit16 = PWR_ON (POLL_CFG_GDSCR) */

/* NFC NXP SN220T (live-dts.txt: i2c@a80000 / nq@28, compatible "qcom,sn-nci").
 * All five pins are strictly outside SM8650 qcom,gpios-reserved = <36, 37, 38, 39, 74>. */
#define WPERIPH_NFC_I2C_ADDR            0x28u
#define WPERIPH_NFC_SDA_GPIO            32u             /* qup1_se0_l0 */
#define WPERIPH_NFC_SCL_GPIO            33u             /* qup1_se0_l1 */
#define WPERIPH_NFC_VEN_GPIO            34u             /* qcom,sn-ven (0x22) */
#define WPERIPH_NFC_CLKREQ_GPIO         35u             /* qcom,sn-clkreq (0x23) */
#define WPERIPH_NFC_IRQ_GPIO            75u             /* qcom,sn-irq (0x4b) */

/* PM8550 flash_led@ee00 (live-dts.txt: /soc/qcom,spmi@c42d000/qcom,pm8550@1/qcom,flash_led@ee00). */
#define WPERIPH_SPMI_CORE_PHYS          0x0c400000UL
#define WPERIPH_SPMI_CORE_SIZE          0x00003000UL
#define WPERIPH_SPMI_CNFG_PHYS          0x0c42d000UL
#define WPERIPH_SPMI_CNFG_SIZE          0x00004000UL
#define WPERIPH_SPMI_VERSION            0x000UL
#define WPERIPH_SPMI_FEATURES           0x004UL
#define WPERIPH_SPMI_APID_MAX           ((WPERIPH_SPMI_CORE_SIZE - 0x2000UL) / 4UL)
#define WPERIPH_SPMI_APID_MAP(n)        (0x2000UL + 4UL * (uint32_t)(n))
#define WPERIPH_SPMI_APID_OWNER(n)      (4UL * (uint32_t)(n))
#define WPERIPH_FLASH_PPID              0x1eeu

/* USB DWC3 global/device register page (0x0a600000 + 0xc000, read-only). */
#define WPERIPH_DWC3_PHYS               0x0a60c000UL
#define WPERIPH_DWC3_SIZE               0x00001000UL
#define WPERIPH_DWC3_GCTL               0x110UL
#define WPERIPH_DWC3_GSTS               0x118UL
#define WPERIPH_DWC3_GSNPSID            0x120UL
#define WPERIPH_DWC3_GEVNTADRLO0        0x400UL
#define WPERIPH_DWC3_GEVNTADRHI0        0x404UL
#define WPERIPH_DWC3_GEVNTSIZ0          0x408UL
#define WPERIPH_DWC3_GEVNTCOUNT0        0x40cUL
#define WPERIPH_DWC3_DCFG               0x700UL
#define WPERIPH_DWC3_DCTL               0x704UL
#define WPERIPH_DWC3_DSTS               0x70cUL

struct waffle_dwc3_snapshot {
	bool     valid;
	bool     run_stop;
	bool     halted;
	bool     evnt_masked;
	uint8_t  curmod;                /* GSTS[1:0]: 0=device, 1=host, 2=DRD */
	uint8_t  prtcapdir;             /* GCTL[13:12]: 1=host, 2=device, 3=OTG */
	uint8_t  speed;                 /* DSTS[2:0]: 0=HS, 1=FS, 4=SS, 5=SSP */
	uint8_t  link_state;            /* DSTS[21:18]: 0=U0, 1=U1, 2=U2, 3=U3, ... */
	uint8_t  dev_addr;              /* DCFG[9:3] */
	uint16_t soffn;                 /* DSTS[16:3] */
	uint16_t evnt_size;             /* GEVNTSIZ0[15:0] */
	uint16_t evnt_pending;          /* GEVNTCOUNT0[15:2] bytes */
	uint32_t gsnpsid;
	uint32_t gctl;
	uint32_t gsts;
	uint32_t dcfg;
	uint32_t dctl;
	uint32_t dsts;
	uint64_t evnt_addr;
};

struct waffle_nfc_gpio_snap {
	uint32_t pin;
	uint32_t cfg;
	uint32_t io;
};

struct waffle_periph_snapshot {
	bool     probed;
	uint32_t mode;
	/* NFC SN220T read-only GPIO + GCC QUP1 state */
	bool     nfc_ok;
	struct waffle_nfc_gpio_snap nfc_pins[5];
	uint32_t qup1_vote;
	uint32_t qup1_m_ahb;
	uint32_t qup1_s_ahb;
	/* PM8550 flash_led@ee00 SPMI arbiter state */
	bool     spmi_ok;
	uint32_t spmi_ver;
	uint32_t spmi_chans;
	bool     flash_found;
	uint16_t flash_apid;
	uint8_t  flash_owner;
	/* USB DWC3 read-only state */
	struct waffle_dwc3_snapshot dwc3;
	bool     usb_gdsc_on;
	bool     usb_quiesced;
	bool     usb_quiesce_halted;
};

static struct waffle_periph_snapshot wperiph_snap;
static vm_offset_t wperiph_gcc_va;
static vm_offset_t wperiph_usb_va;

extern void annibale_waffle_usb_glink_snapshot(bool *valid, bool *online,
    int32_t *vbus_uv, int32_t *curr_ua, int32_t *usb_type);

static void waffle_dwc3_decode_snapshot(uint32_t gsnpsid, uint32_t gctl, uint32_t gsts,
    uint32_t dcfg, uint32_t dctl, uint32_t dsts,
    uint32_t evlo, uint32_t evhi, uint32_t evsiz, uint32_t evcnt,
    struct waffle_dwc3_snapshot *out);

static inline void
wperiph_wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

static bool
waffle_periph_usb_gdsc_on(vm_offset_t gva)
{
	if (gva == 0) {
		return false;
	}
	uint32_t gdscr = rd(gva + WPERIPH_GCC_USB30_GDSCR);
	uint32_t cfg = rd(gva + WPERIPH_GCC_USB30_CFG_GDSCR);
	return gdscr != 0xffffffffu && (((gdscr & (1u << 31)) != 0) || ((cfg & (1u << 16)) != 0));
}

static void
waffle_dwc3_read_live(vm_offset_t usb_va, struct waffle_dwc3_snapshot *out)
{
	if (usb_va == 0) {
		bzero(out, sizeof(*out));
		return;
	}
	uint32_t gsnpsid = rd(usb_va + WPERIPH_DWC3_GSNPSID);
	uint32_t gctl = rd(usb_va + WPERIPH_DWC3_GCTL);
	uint32_t gsts = rd(usb_va + WPERIPH_DWC3_GSTS);
	uint32_t dcfg = rd(usb_va + WPERIPH_DWC3_DCFG);
	uint32_t dctl = rd(usb_va + WPERIPH_DWC3_DCTL);
	uint32_t dsts = rd(usb_va + WPERIPH_DWC3_DSTS);
	uint32_t evlo = rd(usb_va + WPERIPH_DWC3_GEVNTADRLO0);
	uint32_t evhi = rd(usb_va + WPERIPH_DWC3_GEVNTADRHI0);
	uint32_t evsiz = rd(usb_va + WPERIPH_DWC3_GEVNTSIZ0);
	uint32_t evcnt = rd(usb_va + WPERIPH_DWC3_GEVNTCOUNT0);
	waffle_dwc3_decode_snapshot(gsnpsid, gctl, gsts, dcfg, dctl, dsts,
	    evlo, evhi, evsiz, evcnt, out);
}

/*
 * Strictly opt-in standalone DWC3 quiesce (boot-arg waffle_usb_quiesce=1, default 0).
 * NEVER set in RAM-only fastboot profiles (would halt resident xnuloader USB transport).
 * Intended only for future 8-core no-loader standalone boots to clear DCTL.RUN_STOP=0
 * and wait boundedly for DSTS.DEVCTRLHLT=1 so wall/Mac charging avoids EP0 timeout storms.
 */
static void
waffle_dwc3_quiesce_if_opted_in(vm_offset_t gva, vm_offset_t usb_va, struct waffle_periph_snapshot *snap)
{
	uint32_t quiesce = 0;

	if (!PE_parse_boot_argn("waffle_usb_quiesce", &quiesce, sizeof(quiesce)) || quiesce != 1u) {
		return;
	}
	if (!snap->usb_gdsc_on || usb_va == 0 || !snap->dwc3.valid) {
		say("wperiph: waffle_usb_quiesce=1 skipped (gdsc=%u valid=%u)\n",
		    snap->usb_gdsc_on ? 1u : 0u, snap->dwc3.valid ? 1u : 0u);
		return;
	}
	uint32_t dctl = rd(usb_va + WPERIPH_DWC3_DCTL);
	if ((dctl & (1u << 31)) != 0) {
		wperiph_wr(usb_va + WPERIPH_DWC3_DCTL, dctl & ~(1u << 31));
	}
	bool halted = false;
	for (unsigned i = 0; i < 50u; i++) {
		if (!waffle_periph_usb_gdsc_on(gva)) {
			break;
		}
		if ((rd(usb_va + WPERIPH_DWC3_DSTS) & (1u << 22)) != 0) {
			halted = true;
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	snap->usb_quiesced = true;
	snap->usb_quiesce_halted = halted;
	if (waffle_periph_usb_gdsc_on(gva)) {
		waffle_dwc3_read_live(usb_va, &snap->dwc3);
	}
	say("wperiph: waffle_usb_quiesce=1 done (halted=%u run=%u dsts=%#x)\n",
	    halted ? 1u : 0u, snap->dwc3.run_stop ? 1u : 0u, snap->dwc3.dsts);
}

/* SM8650 qcom,gpios-reserved = <0x24 0x25 0x26 0x27 0x4a> (36, 37, 38, 39, 74): XPU protected. */
static bool
waffle_periph_gpio_forbidden(uint32_t pin)
{
	return (pin >= 36u && pin <= 39u) || pin == 74u || pin >= 210u;
}

static bool
waffle_dwc3_signature_ok(uint32_t gsnpsid)
{
	uint32_t hi = gsnpsid >> 16;

	return gsnpsid != 0 && gsnpsid != 0xffffffffu &&
	    (hi == 0x5533u || hi == 0x3331u || hi == 0x3332u);
}

static void
waffle_dwc3_decode_snapshot(uint32_t gsnpsid, uint32_t gctl, uint32_t gsts,
    uint32_t dcfg, uint32_t dctl, uint32_t dsts,
    uint32_t evlo, uint32_t evhi, uint32_t evsiz, uint32_t evcnt,
    struct waffle_dwc3_snapshot *out)
{
	bzero(out, sizeof(*out));
	out->gsnpsid = gsnpsid;
	out->gctl = gctl;
	out->gsts = gsts;
	out->dcfg = dcfg;
	out->dctl = dctl;
	out->dsts = dsts;
	out->evnt_addr = ((uint64_t)evhi << 32) | (uint64_t)evlo;
	if (!waffle_dwc3_signature_ok(gsnpsid) || dctl == 0xffffffffu || dsts == 0xffffffffu) {
		out->valid = false;
		return;
	}
	out->valid = true;
	out->curmod = (uint8_t)(gsts & 0x3u);
	out->prtcapdir = (uint8_t)((gctl >> 12) & 0x3u);
	out->speed = (uint8_t)(dsts & 0x7u);
	out->soffn = (uint16_t)((dsts >> 3) & 0x3fffu);
	out->link_state = (uint8_t)((dsts >> 18) & 0xfu);
	out->halted = (dsts & (1u << 22)) != 0;
	out->run_stop = (dctl & (1u << 31)) != 0;
	out->dev_addr = (uint8_t)((dcfg >> 3) & 0x7fu);
	out->evnt_size = (uint16_t)(evsiz & 0xffffu);
	out->evnt_masked = (evsiz & (1u << 31)) != 0;
	out->evnt_pending = (uint16_t)(evcnt & 0xfffcu);
}

static const char *
waffle_dwc3_speed_name(uint8_t spd)
{
	switch (spd) {
	case 0u: return "HS";
	case 1u: return "FS";
	case 4u: return "SS";
	case 5u: return "SSP";
	default: return "UNK";
	}
}

static const char *
waffle_dwc3_mode_name(uint8_t curmod)
{
	switch (curmod) {
	case 0u: return "dev";
	case 1u: return "host";
	case 2u: return "drd";
	default: return "rsv";
	}
}

static void
waffle_periph_probe_once(uint32_t mode)
{
	static const uint32_t nfc_gpios[5] = {
		WPERIPH_NFC_SDA_GPIO,
		WPERIPH_NFC_SCL_GPIO,
		WPERIPH_NFC_VEN_GPIO,
		WPERIPH_NFC_CLKREQ_GPIO,
		WPERIPH_NFC_IRQ_GPIO,
	};
	struct waffle_periph_snapshot snap;

	if (!waffle || mode == 0) {
		return;
	}
	bzero(&snap, sizeof(snap));
	snap.probed = true;
	snap.mode = mode;

	/* 1. NFC SN220T read-only TLMM GPIO + GCC QUP1 status (zero writes, never toggles VEN). */
	vm_offset_t tva = ml_io_map(WPERIPH_TLMM_PHYS, WPERIPH_TLMM_SIZE);
	vm_offset_t gva = ml_io_map(WPERIPH_GCC_PHYS, WPERIPH_GCC_SIZE);
	if (tva != 0) {
		snap.nfc_ok = true;
		for (unsigned i = 0; i < 5u; i++) {
			uint32_t pin = nfc_gpios[i];
			snap.nfc_pins[i].pin = pin;
			if (!waffle_periph_gpio_forbidden(pin)) {
				snap.nfc_pins[i].cfg = rd(tva + 0x1000UL * pin);
				snap.nfc_pins[i].io = rd(tva + 0x1000UL * pin + 4UL);
			}
		}
	}
	if (gva != 0) {
		wperiph_gcc_va = gva;
		snap.qup1_vote = rd(gva + WPERIPH_GCC_QUP1_VOTE);
		snap.qup1_m_ahb = rd(gva + WPERIPH_GCC_QUP1_M_AHB_CBCR);
		snap.qup1_s_ahb = rd(gva + WPERIPH_GCC_QUP1_S_AHB_CBCR);
		snap.usb_gdsc_on = waffle_periph_usb_gdsc_on(gva);
	}

	/* 2. PM8550 flash_led@ee00 (PPID 0x1ee) read-only SPMI arbiter APID & EE owner check. */
	vm_offset_t core_va = ml_io_map(WPERIPH_SPMI_CORE_PHYS, WPERIPH_SPMI_CORE_SIZE);
	vm_offset_t cnfg_va = ml_io_map(WPERIPH_SPMI_CNFG_PHYS, WPERIPH_SPMI_CNFG_SIZE);
	if (core_va != 0 && cnfg_va != 0) {
		snap.spmi_ok = true;
		snap.spmi_ver = rd(core_va + WPERIPH_SPMI_VERSION);
		uint32_t ch = rd(core_va + WPERIPH_SPMI_FEATURES) & 0x7ffu;
		if (ch > WPERIPH_SPMI_APID_MAX) {
			ch = (uint32_t)WPERIPH_SPMI_APID_MAX;
		}
		snap.spmi_chans = ch;
		for (uint32_t n = 0; n < ch; n++) {
			uint32_t map = rd(core_va + WPERIPH_SPMI_APID_MAP(n));
			if (map == 0) {
				continue;
			}
			uint32_t ppid = (map >> 8) & 0xfffu;
			if (ppid == WPERIPH_FLASH_PPID) {
				uint8_t owner = (uint8_t)(rd(cnfg_va + WPERIPH_SPMI_APID_OWNER(n)) & 7u);
				if (!snap.flash_found || owner == 0u) {
					snap.flash_found = true;
					snap.flash_apid = (uint16_t)n;
					snap.flash_owner = owner;
				}
			}
		}
	}

	/* 3. USB DWC3 (0x0a60c000) read-only link/role/event-ring state (skipped when mode == 2 or GDSC off). */
	if (mode == 1u && snap.usb_gdsc_on) {
		vm_offset_t usb_va = ml_io_map(WPERIPH_DWC3_PHYS, WPERIPH_DWC3_SIZE);
		if (usb_va != 0) {
			wperiph_usb_va = usb_va;
			waffle_dwc3_read_live(usb_va, &snap.dwc3);
			waffle_dwc3_quiesce_if_opted_in(gva, usb_va, &snap);
		}
	}

	lck_mtx_lock(&sensors_lck);
	wperiph_snap = snap;
	lck_mtx_unlock(&sensors_lck);

	say("wperiph: nfc(sn220t@0x%02x) ok=%u g32=%#x/%u g33=%#x/%u ven34=%#x/%u clk35=%#x/%u irq75=%#x/%u qup1_v=%#x m=%#x s=%#x\n",
	    WPERIPH_NFC_I2C_ADDR, snap.nfc_ok ? 1u : 0u,
	    snap.nfc_pins[0].cfg, snap.nfc_pins[0].io & 1u,
	    snap.nfc_pins[1].cfg, snap.nfc_pins[1].io & 1u,
	    snap.nfc_pins[2].cfg, snap.nfc_pins[2].io & 1u,
	    snap.nfc_pins[3].cfg, snap.nfc_pins[3].io & 1u,
	    snap.nfc_pins[4].cfg, snap.nfc_pins[4].io & 1u,
	    snap.qup1_vote, snap.qup1_m_ahb, snap.qup1_s_ahb);
	say("wperiph: spmi ver=%#x ch=%u flash_0x1ee found=%u apid=%u owner=%u | gnss qmi_loc=0x10 ready=0 (mpss L3)\n",
	    snap.spmi_ver, snap.spmi_chans, snap.flash_found ? 1u : 0u,
	    snap.flash_apid, snap.flash_owner);
	if (snap.dwc3.valid) {
		say("wperiph: dwc3 id=%#x mode=%s cap=%u run=%u hlt=%u spd=%s lnk=U%u addr=%u soffn=%u ev0=%#llx sz=%u pend=%u\n",
		    snap.dwc3.gsnpsid, waffle_dwc3_mode_name(snap.dwc3.curmod), snap.dwc3.prtcapdir,
		    snap.dwc3.run_stop ? 1u : 0u, snap.dwc3.halted ? 1u : 0u,
		    waffle_dwc3_speed_name(snap.dwc3.speed), snap.dwc3.link_state,
		    snap.dwc3.dev_addr, snap.dwc3.soffn,
		    (unsigned long long)snap.dwc3.evnt_addr, snap.dwc3.evnt_size, snap.dwc3.evnt_pending);
	} else {
		say("wperiph: dwc3 skipped_or_invalid (mode=%u id=%#x)\n", mode, snap.dwc3.gsnpsid);
	}
}

/* ---- Read-only sysctls for extended SSC sensors and waffle peripheral survey -------------------- */

static int
sysctl_als_back_lux(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	int value;

	lck_mtx_lock(&sensors_lck);
	value = (int)sensor_state.back_als_lux;
	lck_mtx_unlock(&sensors_lck);
	return sysctl_io_number(req, value, sizeof(value), NULL, NULL);
}

static int
sysctl_mag_state(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	char text[128];
	bool valid;
	uint32_t seq;
	int32_t xyz[3];
	uint64_t status;

	lck_mtx_lock(&sensors_lck);
	valid = ssc_srv_up && ssc_mag.suid.valid && ssc_mag.sample.received_at != 0;
	seq = ssc_mag.sample.sequence;
	memcpy(xyz, ssc_mag.sample.sensor_xyz_milli, sizeof(xyz));
	status = ssc_mag.sample.ssc_status;
	lck_mtx_unlock(&sensors_lck);

	int n = snprintf(text, sizeof(text), "valid=%u seq=%u x=%d y=%d z=%d status=%llu",
	    valid ? 1u : 0u, seq, xyz[0], xyz[1], xyz[2], (unsigned long long)status);
	return n < 0 ? ENXIO : SYSCTL_OUT(req, text, MIN((size_t)n + 1u, sizeof(text)));
}

static int
sysctl_pressure_state(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	char text[96];
	bool valid;
	uint32_t seq;
	int32_t mhpa;
	uint64_t status;

	lck_mtx_lock(&sensors_lck);
	valid = ssc_srv_up && ssc_pressure.suid.valid && ssc_pressure.received_at != 0;
	seq = ssc_pressure.sequence;
	mhpa = ssc_pressure.pressure_mhpa;
	status = ssc_pressure.ssc_status;
	lck_mtx_unlock(&sensors_lck);

	int n = snprintf(text, sizeof(text), "valid=%u seq=%u mhpa=%d status=%llu",
	    valid ? 1u : 0u, seq, mhpa, (unsigned long long)status);
	return n < 0 ? ENXIO : SYSCTL_OUT(req, text, MIN((size_t)n + 1u, sizeof(text)));
}

static int
sysctl_sensors_ssc_summary(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	char text[192];

	lck_mtx_lock(&sensors_lck);
	int n = snprintf(text, sizeof(text),
	    "up=%u als=%u als_rear=%u wise=%u prox=%u acc=%u gyro=%u mag=%u press=%u front_als=%u lux=%u back_lux=%u src=%#x",
	    ssc_srv_up ? 1u : 0u,
	    ssc_als_suid.valid ? 1u : 0u,
	    ssc_als_rear_suid.valid ? 1u : 0u,
	    ssc_wise_light_suid.valid ? 1u : 0u,
	    ssc_prox_suid.valid ? 1u : 0u,
	    ssc_accel.suid.valid ? 1u : 0u,
	    ssc_gyro.suid.valid ? 1u : 0u,
	    ssc_mag.suid.valid ? 1u : 0u,
	    ssc_pressure.suid.valid ? 1u : 0u,
	    ssc_front_als_seen ? 1u : 0u,
	    sensor_state.sample.als_lux,
	    sensor_state.back_als_lux,
	    sensor_state.sample.source_flags);
	lck_mtx_unlock(&sensors_lck);
	return n < 0 ? ENXIO : SYSCTL_OUT(req, text, MIN((size_t)n + 1u, sizeof(text)));
}

static int
sysctl_waffle_periph(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	char text[384];
	struct waffle_periph_snapshot snap;
	bool glink_ok = false, glink_online = false;
	int32_t glink_vbus_uv = 0, glink_curr_ua = 0, glink_type = 0;

	lck_mtx_lock(&sensors_lck);
	snap = wperiph_snap;
	lck_mtx_unlock(&sensors_lck);

	if (!snap.probed) {
		static const char off_str[] = "probed=0 (set waffle_periph=1 for read-only survey)";
		return SYSCTL_OUT(req, off_str, sizeof(off_str));
	}
	/* Live read-only refresh of USB GDSC + DWC3 state (never touches 0x0a60c000 if mode==2 or GDSC off). */
	if (wperiph_gcc_va != 0) {
		snap.usb_gdsc_on = waffle_periph_usb_gdsc_on(wperiph_gcc_va);
		if (snap.mode == 1u && snap.usb_gdsc_on && wperiph_usb_va != 0) {
			waffle_dwc3_read_live(wperiph_usb_va, &snap.dwc3);
		} else if (!snap.usb_gdsc_on) {
			snap.dwc3.valid = false;
		}
	}
	annibale_waffle_usb_glink_snapshot(&glink_ok, &glink_online, &glink_vbus_uv, &glink_curr_ua, &glink_type);

	int n = snprintf(text, sizeof(text),
	    "probed=1 mode=%u nfc_ok=%u ven34=%u irq75=%u flash_found=%u flash_apid=%u flash_owner=%u "
	    "usb_gdsc=%u dwc3_ok=%u dwc3_id=%#x dwc3_mode=%s dwc3_run=%u dwc3_hlt=%u dwc3_lnk=U%u dwc3_spd=%s "
	    "quiesced=%u/%u glink_usb=%u online=%u vbus_mv=%d ibus_ma=%d type=%d gnss_loc=0",
	    snap.mode, snap.nfc_ok ? 1u : 0u,
	    snap.nfc_pins[2].io & 1u, snap.nfc_pins[4].io & 1u,
	    snap.flash_found ? 1u : 0u, snap.flash_apid, snap.flash_owner,
	    snap.usb_gdsc_on ? 1u : 0u, snap.dwc3.valid ? 1u : 0u, snap.dwc3.gsnpsid,
	    waffle_dwc3_mode_name(snap.dwc3.curmod),
	    snap.dwc3.run_stop ? 1u : 0u, snap.dwc3.halted ? 1u : 0u, snap.dwc3.link_state,
	    waffle_dwc3_speed_name(snap.dwc3.speed),
	    snap.usb_quiesced ? 1u : 0u, snap.usb_quiesce_halted ? 1u : 0u,
	    glink_ok ? 1u : 0u, glink_online ? 1u : 0u,
	    glink_vbus_uv / 1000, glink_curr_ua / 1000, glink_type);
	return n < 0 ? ENXIO : SYSCTL_OUT(req, text, MIN((size_t)n + 1u, sizeof(text)));
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, als_back_lux, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, sysctl_als_back_lux, "I", "rear ambient light sensor illuminance in lux");
SYSCTL_PROC(_kern_annibale, OID_AUTO, mag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, sysctl_mag_state, "A", "SSC magnetometer reading in milli-uT (nT)");
SYSCTL_PROC(_kern_annibale, OID_AUTO, pressure, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, sysctl_pressure_state, "A", "SSC barometric pressure reading in milli-hPa");
SYSCTL_PROC(_kern_annibale, OID_AUTO, sensors_ssc, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, sysctl_sensors_ssc_summary, "A", "ADSP SSC sensor discovery and ALS source summary");
SYSCTL_PROC(_kern_annibale, OID_AUTO, waffle_periph, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, sysctl_waffle_periph, "A", "OnePlus 12 read-only peripheral survey (NFC/SPMI-flash/DWC3/GNSS)");
