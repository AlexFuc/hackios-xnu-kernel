/*
 * OnePlus 12 (waffle): its two NXP TFA9874 speaker amplifiers, included by annibale_audio_amp.c (whose
 * bit-banged I2C, LDO vote and bitfield helpers this uses) and reached through the same four
 * annibale_audio_amp_* calls as the K90's.
 *
 * From the phone (live device tree, ColorOS dmesg, 2026-12-18): both on QUPv3 hub I2C SE7 (i2c-4,
 * 0x99c000; SDA GPIO78, SCL GPIO79), 1.8 V from pm_humu_l15 (RPMh "ldob15", as on the K90); 0x34 is
 * channel 0 (reset GPIO173), 0x35 channel 1 (reset GPIO178); "Revision register: reg 0xc74, TFA9874
 * detected" for both. The reset line is active high (tfa98xx_v6.c: 1, then 0).
 *
 * The TFA9874 has no CoolFlux DSP ("9874_dummy.patch"; its speaker protection runs on the audio DSP from
 * the container's .msg files, which are not sent here), so starting it is register writes only, as
 * OnePlus's tfa98xx-v6 driver does for a probus device (tfaRunStartup_v6, tfa_dev_set_state):
 *   I2CR, tfa9874_specific (keys, then rev 0x0c74's table), AUDFS/FRACTDEL restored, the container's
 *   device list and its "speaker" profile (bitfields up to the Default marker), then INIT_CF
 *   (MANSCONF=1, PWDN=0, wait for CLKS -- needs the I2S bit clock) and OPERATING (AMPE=1).
 * The vendor's INIT_CF also sets MTPOTC through tfa98xx_set_mtp_v6 and toggles FAIM protection: an MTP
 * write, which is not done here. The tables below are this phone's tfa98xx.cnt (OPPO 9874, PM3_01,
 * 5909 bytes, sha256 871cb58e...), decoded item by item.
 *
 * Boot-arg waffle_amp=1: probe (supply, reset, bus scan, revision of both), left powered down.
 *         waffle_amp=2: also the cold configuration of both in powerdown, read back, left powered down.
 * annibale_audio_amp_power(true) runs the whole start (the AudioReach path calls it once I2S1 runs).
 */

#define WAFFLE_AMP_SDA          78u
#define WAFFLE_AMP_SCL          79u
#define WAFFLE_AMP_RST0         173u    /* 0x34, channel 0 */
#define WAFFLE_AMP_RST1         178u    /* 0x35, channel 1 */
#define WAFFLE_AMP_ADDR0        0x34u
#define WAFFLE_AMP_ADDR1        0x35u
#define WAFFLE_AMP_REV          0x0c74u

/* TFA9874 bitfields (tfa9874_tfafieldnames.h), bf = reg << 8 | pos << 4 | (width - 1) */
#define T74_BF_PWDN             0x0000u
#define T74_BF_I2CR             0x0010u
#define T74_BF_AMPE             0x0030u
#define T74_BF_DCA              0x0040u /* reg 0x00[4]: activate DCDC boost converter (0 = VBAT direct) */
#define T74_BF_MANSCONF         0x0120u
#define T74_BF_AUDFS            0x0203u
#define T74_BF_INPLEV           0x0240u /* reg 0x02[4]: TDM input attenuation (1 = -6 dB) */
#define T74_BF_FRACTDEL         0x0255u
#define T74_BF_CLKS             0x1170u
#define T74_BF_MANSTATE         0x1433u
#define T74_BF_TDME             0x2040u /* reg 0x20[4]: enable TDM interface (must be 0 while editing TDM format) */
#define T74_BF_TDMCLINV         0x2060u /* reg 0x20[6]: BCK clock polarity inversion (0 = ColorOS default) */
#define T74_BF_TDMFSPOL         0x20b0u /* reg 0x20[11]: FS polarity (1 = active low, standard I2S) */
#define T74_BF_TDMNBCK          0x20c3u /* reg 0x20[15:12]: N-BCK per FS (0 = 32, 1 = 48, 2 = 64) */
#define T74_BF_TDMSLLN          0x2144u /* reg 0x21[8:4]: slot length - 1 (15 or 31) */
#define T74_BF_TDMDEL           0x21e0u /* reg 0x21[14]: 1-BCK data delay after FS edge (1 = I2S) */
#define T74_BF_TDMADJ           0x21f0u /* reg 0x21[15]: data adjustment */
#define T74_BF_TDMSSIZE         0x2224u /* reg 0x22[6:2]: sample size - 1 (15, 23, or 31) */
#define T74_BF_TDMDCE           0x2310u /* reg 0x23[1]: enable TDM sink 1 (cross-channel DCDC boost tracking) */
#define T74_BF_TDMCSE           0x2330u /* reg 0x23[3]: current sense TX feedback on DATAO (SD0) */
#define T74_BF_TDMVSE           0x2340u /* reg 0x23[4]: voltage sense TX feedback on DATAO (SD0) */
#define T74_BF_TDMSPKG          0x6163u /* reg 0x61[9:6] (ctrl_attr): speaker ATTENUATION 0..15; gain = (INPLEV ? 15 : 21) - val dB */
#define T74_BF_LNMODE           0x62e1u /* reg 0x62[15:14]: low-noise/gain mode (3 = factory DCA=0 setting) */
#define T74_BF_DCIE             0x7090u /* reg 0x70[9]: DCDC boost adaptive enable (0 = disabled) */
#define T74_BF_DCDIS            0x70e0u /* reg 0x70[14]: DCDC boost converter disable (1 = disabled / VBAT direct) */
#define T74_BF_SWPROFIL         0xee0fu
#define T74_BF_SWVSTEP          0xef0fu
#define T74_REG_REV             0x03u
#define T74_REG_STATUS0         0x10u
#define T74_REG_IRQ_STATUS      0x40u
#define T74_REG_IRQ_CLEAR       0x44u
#define T74_REG_IRQ_ENABLE      0x48u
#define T74_PROFILE_SPEAKER     1u      /* the container's second profile */
#define T74_TDMSPKG_DEFAULT     5u      /* vendor 'speaker' profile: +16 dB (INPLEV=0, requires NXP 0x1700b911 DSP) */
#define T74_TDMSPKG_DEFAULT_TOP 13u     /* safe no-DSP default for 0x34 top earpiece: 0xd = +2 dB (INPLEV=1, ColorOS unprotected receiver limit) */
#define T74_TDMSPKG_DEFAULT_BOT 10u     /* safe no-DSP default for 0x35 bottom speaker: 0xa = +5 dB (INPLEV=1, >2.4 dB margin at 3.7V VBAT) */
#define T74_TDMSPKG_MIN_GAIN    0xfu    /* maximum attenuation: +6 dB (INPLEV=0) / 0 dB (INPLEV=1) */

/* tfa9874_specific(), revision 0x0c74 */
static const struct tfa_reg_val t74_rev_c74[] = {
	{ 0x02, 0x22c8 }, { 0x52, 0x57dc }, { 0x53, 0x003e }, { 0x56, 0x0400 }, { 0x61, 0x0110 },
	{ 0x6f, 0x00a5 }, { 0x70, 0x07f8 }, { 0x73, 0x0047 }, { 0x74, 0x5098 }, { 0x75, 0x8d28 },
	{ 0x80, 0x0000 }, { 0x83, 0x0799 }, { 0x84, 0x0081 },
};

/*
 * The device lists "P" (0x34) and "Q" (0x35) after their three key registers (0x0f = 0x5a6b,
 * 0xa1 = 0x005a, 0xa0 = 0x005a, written by t74_unlock_cnt()): the same but for TDMCSS, TDMVSS,
 * TDMSPKS, TDMDCS and DCMCC, which come from t74_dev_channel[].
 */
static const struct tfa_bf_val t74_dev_common[] = {
	{ 0x20c3, 0x2 },  /* TDMNBCK */        { 0x2144, 0x1f }, /* TDMSLLN */        { 0x2224, 0x1f }, /* TDMSSIZE */
	{ 0x2330, 0x1 },  /* TDMCSE */         { 0x2340, 0x0 },  /* TDMVSE */
	{ 0xffff, 0 },    /* the channel's TDMCSS and TDMVSS go here */
	{ 0x6802, 0x3 },  /* TDMSRCMAP */      { 0x0401, 0x0 },  /* REFCKEXT */
	{ 0xfffe, 0 },    /* the channel's TDMSPKS and TDMDCS go here */
	{ 0x2310, 0x1 },  /* TDMDCE */         { 0x0240, 0x0 },  /* INPLEV (0 dB) */  { 0x6163, 0x8 },  /* TDMSPKG */
	{ 0x6123, 0xf },  /* TDMDCG */         { 0x6831, 0x1 },  { 0x6851, 0x2 },     { 0x0255, 0x16 }, /* FRACTDEL */
	{ 0x5257, 0xbe }, /* AMPGAIN */        { 0x8790, 0x0 },  { 0x6505, 0x1 },     { 0x5350, 0x1 },
	{ 0x64e1, 0x0 },  /* LPM1MODE */       { 0x5690, 0x0 },  { 0x6f02, 0x5 },     { 0x6f72, 0x1 },
	{ 0x7071, 0x3 },  { 0x7430, 0x1 },     { 0x7494, 0x8 },  { 0x75f0, 0x1 },     { 0x74f0, 0x0 },
	{ 0x8001, 0x0 },  { 0x8305, 0x19 },    { 0x8364, 0x1e }, { 0x8453, 0x4 },     { 0x5150, 0x0 },
	{ 0x5844, 0x1 },  { 0x6f50, 0x1 },     { 0x8510, 0x1 },  { 0x8530, 0x0 },     { 0x8540, 0x0 },
	{ 0x8801, 0x2 },  { 0x8440, 0x0 },     { 0xc4d0, 0x0 },  { 0xb050, 0x0 },
	{ 0xfffd, 0 },    /* the channel's DCMCC goes here */
	{ 0x7444, 0xa },  { 0x7534, 0x5 },     { 0x7584, 0x10 }, { 0x7635, 0x1e },    { 0x7695, 0x37 },
};

/* per channel: TDMCSS 0x26c3, TDMVSS 0x2703, TDMSPKS 0x2603, TDMDCS 0x2643, DCMCC 0x7033 */
static const uint16_t t74_dev_channel[2][5] = {
	{ 0x0, 0x1, 0x0, 0x1, 0xa },    /* "P", 0x34 */
	{ 0x1, 0x0, 0x1, 0x0, 0xb },    /* "Q", 0x35 */
};

/* the "speaker" profile, both devices, up to its Default marker */
static const struct tfa_bf_val t74_prof_speaker[] = {
	{ 0x64e1, 0x0 }, { 0x2310, 0x1 }, { 0x0040, 0x1 }, { 0x6163, 0x8 }, { 0x0240, 0x0 }, { 0x62e1, 0x0 },
};

static const uint8_t waffle_amp_addr[2] = { WAFFLE_AMP_ADDR0, WAFFLE_AMP_ADDR1 };
static const unsigned waffle_amp_rst[2] = { WAFFLE_AMP_RST0, WAFFLE_AMP_RST1 };
static bool waffle_amp_found[2], waffle_amp_configured[2];
static uint16_t waffle_amp_rev[2];

static void
waffle_amp_pins(void)
{
	amp_pin_sda = WAFFLE_AMP_SDA;
	amp_pin_scl = WAFFLE_AMP_SCL;
	amp_pin_rst_top = WAFFLE_AMP_RST0;
	amp_pin_rst_bot = WAFFLE_AMP_RST1;
}

static bool
t74_unlock_cnt(uint8_t addr)
{
	return amp_reg_write16(addr, 0x0f, 0x5a6b) && amp_reg_write16(addr, 0xa1, 0x005a) &&
	       amp_reg_write16(addr, 0xa0, 0x005a);
}

/* tfa98xx_init_v6(): I2CR, then tfa9874_specific() */
static bool
t74_init_hw(uint8_t addr, uint16_t rev)
{
	uint16_t fb = 0, control = 0;

	if (!amp_reg_write16(addr, 0x00, 0x0002) || !amp_reg_read16(addr, 0x00, &control)) {
		return false;
	}
	/* key 1 from the challenge in 0xfb, then key 2 (tfa98xx_key2_v6(tfa, 0)) */
	if (!amp_reg_write16(addr, 0x0f, 0x5a6b) || !amp_reg_read16(addr, 0xfb, &fb) ||
	    !amp_reg_write16(addr, 0xa0, (uint16_t)(fb ^ 0x005a)) ||
	    !amp_reg_write16(addr, 0x0f, 0x5a6b) || !amp_reg_write16(addr, 0xa1, 0x005a)) {
		return false;
	}
	if (rev != WAFFLE_AMP_REV) {
		say("waffle: %#x is revision %#x, not %#x: no table for it, nothing more written\n", addr, rev,
		    WAFFLE_AMP_REV);
		return false;
	}
	return tfa_write_reg_table(addr, t74_rev_c74, sizeof(t74_rev_c74) / sizeof(t74_rev_c74[0]));
}

static bool
t74_channel_enabled(unsigned ch)
{
	uint32_t solo = 0;

	if (PE_parse_boot_argn("waffle_amp_solo", &solo, sizeof(solo))) {
		if (solo == 1u) {
			return ch == 0u;
		}
		if (solo == 2u) {
			return ch == 1u;
		}
	}
	if (amp_route == ANNIBALE_AUDIO_ROUTE_RECEIVER) {
		return ch == 0u;
	}
	return true;
}

static uint16_t
t74_ana_gain_for_channel(unsigned ch)
{
	uint32_t forced = 0xffu;

	/*
	 * TFA9874 TDMSPKG (0x61[9:6], ctrl_attr) is ATTENUATION, not gain:
	 *   0x0 -> +21 dB (maximum), 0x5 -> +16 dB (vendor 'speaker'), 0xf -> +6 dB (minimum).
	 * With INPLEV=1 (-6 dB), subtract another 6 dB. The defaults are kept low (0xd..0xf) so a
	 * full-scale PCM stream cannot clip or overdrive the speakers without the NXP DSP. Always
	 * drop to 0xf when muted.
	 */
	if (current_muted) {
		return T74_TDMSPKG_MIN_GAIN;
	}
	if (ch == 0u && PE_parse_boot_argn("waffle_amp_anavol_top", &forced, sizeof(forced)) && forced <= 0xfu) {
		return (uint16_t)forced;
	}
	if (PE_parse_boot_argn("waffle_amp_anavol", &forced, sizeof(forced)) && forced <= 0xfu) {
		return (uint16_t)forced;
	}
	return (ch == 0u) ? T74_TDMSPKG_DEFAULT_TOP : T74_TDMSPKG_DEFAULT_BOT;
}

/* tfaRunStartup_v6() up to INIT_CF: every write made with the device powered down */
static bool
t74_configure(unsigned ch)
{
	uint8_t addr = waffle_amp_addr[ch];
	uint16_t audfs = 0, fractdel = 0;
	/* Without NXP 0x1700b911 excursion DSP, default to nodca=1 (VBAT direct ~3.8-4.2 V rail,
	 * DCA=0/TDMDCE=0/DCDIS=1/DCIE=0/LNMODE=3), inplev=1 (-6 dB TDM input pad so 0 dBFS peaks
	 * stay strictly below VBAT without Class-D clipping), and clkinv=0 (standard Philips I2S). */
	uint32_t nodca = 1, inplev = 1, clkinv = 0, solo = 0;
	uint32_t amp_bits = 0, reach_bits = 24u, fb = 0;
	uint32_t fspol = 0xffu, tdmdel = 0xffu, tdmadj = 0xffu, ssize = 0xffu;

	waffle_amp_configured[ch] = false;
	if (!tfa_get_bf(addr, T74_BF_AUDFS, &audfs) || !tfa_get_bf(addr, T74_BF_FRACTDEL, &fractdel) ||
	    !t74_init_hw(addr, waffle_amp_rev[ch]) ||
	    !tfa_set_bf(addr, T74_BF_AUDFS, audfs) || !tfa_set_bf(addr, T74_BF_FRACTDEL, fractdel) ||
	    !t74_unlock_cnt(addr)) {
		return false;
	}
	/* Mask and clear latched IRQs, then disable TDM (TDME=0) before updating TDM format registers.
	 * Modifying TDMNBCK/TDMSLLN/TDMSSIZE while POR TDME=1 leaves TFA9874 stuck in TDMERR=1 / TDMSTAT=7. */
	if (!amp_reg_write16(addr, T74_REG_IRQ_ENABLE, 0x0000u) ||
	    !amp_reg_write16(addr, T74_REG_IRQ_CLEAR, 0xffffu) ||
	    !tfa_set_bf(addr, T74_BF_TDME, 0u)) {
		return false;
	}
	for (size_t i = 0; i < sizeof(t74_dev_common) / sizeof(t74_dev_common[0]); i++) {
		const struct tfa_bf_val *item = &t74_dev_common[i];
		const uint16_t *own = t74_dev_channel[ch];
		bool ok;

		if (item->bf == 0xffff) {
			ok = tfa_set_bf(addr, 0x26c3, own[0]) && tfa_set_bf(addr, 0x2703, own[1]);
		} else if (item->bf == 0xfffe) {
			ok = tfa_set_bf(addr, 0x2603, own[2]) && tfa_set_bf(addr, 0x2643, own[3]);
		} else if (item->bf == 0xfffd) {
			ok = tfa_set_bf(addr, 0x7033, own[4]);
		} else {
			ok = tfa_set_bf(addr, item->bf, item->val);
		}
		if (!ok) {
			say("waffle: %#x: device item %u (%#06x) not written\n", addr, (unsigned)i, item->bf);
			return false;
		}
	}
	if (!tfa_write_bf_table(addr, t74_prof_speaker, sizeof(t74_prof_speaker) / sizeof(t74_prof_speaker[0])) ||
	    !tfa_set_bf(addr, T74_BF_SWPROFIL, T74_PROFILE_SPEAKER + 1) || !tfa_set_bf(addr, T74_BF_SWVSTEP, 1)) {
		return false;
	}
	/*
	 * Boot-arg A/B acoustic & TDM overrides (applied while TDME=0, zero playback I2C cost):
	 *   waffle_amp_nodca=1  : DCA=0 + TDMDCE=0 (VBAT direct, no adaptive boost or cross-channel tracking)
	 *   waffle_amp_nodca=2  : DCA=1 + TDMDCE=0 (default: keeps DCA, disables cross-channel DCDC tracking)
	 *   waffle_amp_inplev=1 : INPLEV=1 (-6 dB TDM input attenuation; default 1)
	 *   waffle_amp_clkinv=1 : TDMCLINV=1 (invert BCK clock sampling edge)
	 *   waffle_amp_fb=0|1   : TDMCSE/TDMVSE TX feedback on SD0 (default 0: no ADSP VI-sense consumer)
	 *   waffle_amp_bits=16|24|32 : match I2S slot width (16 -> 32 BCK/16-bit slot; 24/32 -> 64 BCK/32-bit slot)
	 *   waffle_amp_ssize=15..31  : override TDMSSIZE sample bits - 1
	 *   waffle_amp_fspol/tdmdel/tdmadj=0|1 : optional I2S framing overrides
	 */
	(void)PE_parse_boot_argn("waffle_amp_nodca", &nodca, sizeof(nodca));
	(void)PE_parse_boot_argn("waffle_amp_inplev", &inplev, sizeof(inplev));
	(void)PE_parse_boot_argn("waffle_amp_clkinv", &clkinv, sizeof(clkinv));
	(void)PE_parse_boot_argn("waffle_amp_solo", &solo, sizeof(solo));
	(void)PE_parse_boot_argn("waffle_amp_fb", &fb, sizeof(fb));
	(void)PE_parse_boot_argn("reach_bits", &reach_bits, sizeof(reach_bits));
	if (!PE_parse_boot_argn("waffle_amp_bits", &amp_bits, sizeof(amp_bits))) {
		amp_bits = (reach_bits == 16u) ? 16u : 32u;
	}
	if (amp_bits == 16u) {
		if (!tfa_set_bf(addr, T74_BF_TDMNBCK, 0u) ||
		    !tfa_set_bf(addr, T74_BF_TDMSLLN, 15u) ||
		    !tfa_set_bf(addr, T74_BF_TDMSSIZE, 15u)) {
			return false;
		}
	}
	if (PE_parse_boot_argn("waffle_amp_ssize", &ssize, sizeof(ssize)) && ssize <= 31u) {
		if (!tfa_set_bf(addr, T74_BF_TDMSSIZE, (uint16_t)ssize)) {
			return false;
		}
	}
	if (PE_parse_boot_argn("waffle_amp_fspol", &fspol, sizeof(fspol)) && fspol <= 1u) {
		if (!tfa_set_bf(addr, T74_BF_TDMFSPOL, (uint16_t)fspol)) {
			return false;
		}
	}
	if (PE_parse_boot_argn("waffle_amp_tdmdel", &tdmdel, sizeof(tdmdel)) && tdmdel <= 1u) {
		if (!tfa_set_bf(addr, T74_BF_TDMDEL, (uint16_t)tdmdel)) {
			return false;
		}
	}
	if (PE_parse_boot_argn("waffle_amp_tdmadj", &tdmadj, sizeof(tdmadj)) && tdmadj <= 1u) {
		if (!tfa_set_bf(addr, T74_BF_TDMADJ, (uint16_t)tdmadj)) {
			return false;
		}
	}
	if (fb == 0u) {
		if (!tfa_set_bf(addr, T74_BF_TDMCSE, 0u) || !tfa_set_bf(addr, T74_BF_TDMVSE, 0u)) {
			return false;
		}
	}
	if (nodca == 1u) {
		if (!tfa_set_bf(addr, T74_BF_DCA, 0u) || !tfa_set_bf(addr, T74_BF_TDMDCE, 0u) ||
		    !tfa_set_bf(addr, T74_BF_DCDIS, 1u) || !tfa_set_bf(addr, T74_BF_DCIE, 0u) ||
		    !tfa_set_bf(addr, T74_BF_LNMODE, 3u)) {
			return false;
		}
	} else if (nodca == 2u) {
		if (!tfa_set_bf(addr, T74_BF_DCA, 1u) || !tfa_set_bf(addr, T74_BF_TDMDCE, 0u)) {
			return false;
		}
	} else {
		if (!tfa_set_bf(addr, T74_BF_DCA, 1u)) {
			return false;
		}
	}
	if (!tfa_set_bf(addr, T74_BF_INPLEV, inplev != 0u ? 1u : 0u)) {
		return false;
	}
	if (clkinv != 0u) {
		if (!tfa_set_bf(addr, T74_BF_TDMCLINV, 1u)) {
			return false;
		}
	}
	/* Re-enable TDM interface cleanly after all TDM format/slot/sense fields are written. */
	if (!tfa_set_bf(addr, T74_BF_TDME, 1u)) {
		return false;
	}
	{
		uint16_t pkg = t74_ana_gain_for_channel(ch);
		int gain_db = (inplev != 0u ? 15 : 21) - (int)pkg;
		say("waffle: %#x cfg: bits=%u fb=%u nodca=%u inplev=%u clkinv=%u solo=%u tdmskg=%u (%+d dB)\n",
		    addr, amp_bits, fb != 0u ? 1u : 0u, nodca, inplev != 0u ? 1u : 0u,
		    clkinv != 0u ? 1u : 0u, solo, pkg, gain_db);
	}
	waffle_amp_configured[ch] = true;
	return true;
}

static void
t74_readback(unsigned ch, const char *when)
{
	static const uint8_t regs[] = {
		0x00, 0x01, 0x02, 0x04, 0x10, 0x11, 0x13, 0x14, 0x20, 0x21, 0x22, 0x23, 0x26, 0x27, 0x40, 0x52, 0x61
	};
	uint16_t v[sizeof(regs)] = { 0 };
	uint8_t addr = waffle_amp_addr[ch];

	for (unsigned i = 0; i < sizeof(regs); i++) {
		(void)amp_reg_read16(addr, regs[i], &v[i]);
	}
	say("waffle: %#x %s: 00=%04x 01=%04x 02=%04x 04=%04x 10=%04x 11=%04x 13=%04x 14=%04x 20=%04x 21=%04x 22=%04x 23=%04x 26=%04x 27=%04x 40=%04x 52=%04x 61=%04x\n",
	    addr, when, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13], v[14],
	    v[15], v[16]);
}

static void
t74_readback_tdm(unsigned ch, const char *when)
{
	static const uint8_t regs[] = { 0x10, 0x11, 0x13, 0x14, 0x22 };
	uint16_t v[sizeof(regs)] = { 0 };
	uint8_t addr = waffle_amp_addr[ch];

	for (unsigned i = 0; i < sizeof(regs); i++) {
		(void)amp_reg_read16(addr, regs[i], &v[i]);
	}
	say("waffle: %#x tdm (%s): 10=%04x 11=%04x 13=%04x 14=%04x 22=%04x\n",
	    addr, when, v[0], v[1], v[2], v[3], v[4]);
}

/* Only during a silence window. A live volume update must never block PCM on I2C. */
static bool
t74_slew(uint8_t addr, uint16_t from, uint16_t to)
{
	if (from > 15u || to > 15u) {
		return false;
	}
	while (from != to) {
		/* At most 2 dB per step, ending exactly at the calibrated code. */
		if (from < to) {
			from = (uint16_t)MIN(from + 2u, (unsigned)to);
		} else {
			from = (uint16_t)(from - MIN(2u, (unsigned)(from - to)));
		}
		if (!tfa_set_bf(addr, T74_BF_TDMSPKG, from)) {
			return false;
		}
		delay_for_interval(500, NSEC_PER_USEC);
	}
	uint16_t actual = 0;
	return tfa_get_bf(addr, T74_BF_TDMSPKG, &actual) && actual == to;
}

static bool
t74_powerdown(unsigned ch)
{
	uint8_t addr = waffle_amp_addr[ch];
	uint16_t state = 0xf;
	/* Ramp analog gain down to minimum (TDMSPKG=0xf, +6 dB) before clearing AMPE, then let bridge settle. */
	uint16_t gain = 0;
	if (!tfa_get_bf(addr, T74_BF_TDMSPKG, &gain) || !t74_slew(addr, gain, T74_TDMSPKG_MIN_GAIN)) {
		/* Still disable the bridge on an I2C error. */
		say("waffle: %#x: gain down failed, forcing standby\n", addr);
		(void)tfa_set_bf(addr, T74_BF_TDMSPKG, T74_TDMSPKG_MIN_GAIN);
	}
	delay_for_interval(2, NSEC_PER_MSEC);
	bool ampe = tfa_set_bf(addr, T74_BF_AMPE, 0);

	delay_for_interval(10, NSEC_PER_MSEC);
	bool pwdn = tfa_set_bf(addr, T74_BF_PWDN, 1);
	for (unsigned i = 0; i < 50 && pwdn; i++) {
		if (!tfa_get_bf(addr, T74_BF_MANSTATE, &state) || state == 0) {
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	return ampe && pwdn && state == 0;
}

/* Bring both TFA9874 chips from INIT_CF -> OPERATING in parallel so shared delays only pay once (~40 ms total). */
static bool
t74_start_pair(bool *zero_out, bool *one_out)
{
	static bool first_readback_done;
	uint16_t clks[2] = { 0, 0 }, state[2] = { 0, 0 };
	bool enabled[2], want_amp[2];
	bool ok[2] = { true, true };

	for (unsigned ch = 0; ch < 2; ch++) {
		uint8_t addr = waffle_amp_addr[ch];
		enabled[ch] = t74_channel_enabled(ch);
		want_amp[ch] = !current_muted && enabled[ch];
		if (!enabled[ch]) {
			/* Keep disabled channel (e.g. bottom 0x35 on receiver route) fully powered down. */
			ok[ch] = t74_powerdown(ch);
			continue;
		}
		if (!waffle_amp_configured[ch] && !t74_configure(ch)) {
			say("waffle: %#x: configuration failed\n", addr);
			ok[ch] = false;
			continue;
		}
		if (!tfa_set_bf(addr, T74_BF_TDMSPKG, T74_TDMSPKG_MIN_GAIN) ||
		    !tfa_set_bf(addr, T74_BF_MANSCONF, 1) || !tfa_set_bf(addr, T74_BF_PWDN, 0)) {
			ok[ch] = false;
		}
	}
	for (unsigned i = 0; i < 50 && (ok[0] || ok[1]); i++) {
		bool all_ready = true;
		for (unsigned ch = 0; ch < 2; ch++) {
			if (!enabled[ch] || !ok[ch] || clks[ch] == 1) {
				continue;
			}
			if (!tfa_get_bf(waffle_amp_addr[ch], T74_BF_CLKS, &clks[ch])) {
				ok[ch] = false;
			} else if (clks[ch] != 1) {
				all_ready = false;
			}
		}
		if (all_ready) {
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	for (unsigned ch = 0; ch < 2; ch++) {
		if (enabled[ch] && ok[ch] && clks[ch] != 1) {
			say("waffle: %#x: no stable clock (CLKS 0): is the I2S bit clock running?\n", waffle_amp_addr[ch]);
			t74_readback(ch, "without a clock");
			ok[ch] = false;
		}
	}
	if (!ok[0] || !ok[1]) {
		*zero_out = ok[0];
		*one_out = ok[1];
		return false;
	}
	delay_for_interval(5, NSEC_PER_MSEC);
	for (unsigned ch = 0; ch < 2; ch++) {
		if (!enabled[ch]) {
			continue;
		}
		if (!tfa_set_bf(waffle_amp_addr[ch], T74_BF_AMPE, want_amp[ch] ? 1 : 0)) {
			ok[ch] = false;
		}
	}
	for (unsigned i = 0; i < 100 && ok[0] && ok[1]; i++) {
		bool all_ready = true;
		for (unsigned ch = 0; ch < 2; ch++) {
			if (!enabled[ch]) {
				continue;
			}
			uint16_t target = want_amp[ch] ? 9u : 6u;
			if (state[ch] >= target) {
				continue;
			}
			if (!tfa_get_bf(waffle_amp_addr[ch], T74_BF_MANSTATE, &state[ch])) {
				ok[ch] = false;
				all_ready = false;
				break;
			}
			if (state[ch] < target) {
				all_ready = false;
			}
		}
		if (all_ready) {
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	if (ok[0] && ok[1] && ((state[0] >= 9u && want_amp[0]) || (state[1] >= 9u && want_amp[1]))) {
		delay_for_interval(2, NSEC_PER_MSEC);
		for (unsigned ch = 0; ch < 2; ch++) {
			uint8_t addr = waffle_amp_addr[ch];
			if (enabled[ch] && state[ch] >= 9u && want_amp[ch]) {
				uint16_t dummy = 0;
				if (!t74_slew(addr, T74_TDMSPKG_MIN_GAIN, t74_ana_gain_for_channel(ch)) ||
				    !tfa_get_bf(addr, T74_BF_CLKS, &clks[ch]) || clks[ch] != 1u) {
					say("waffle: %#x: gain verification or BCLK failed\n", addr);
					ok[ch] = false;
					continue;
				}
				(void)amp_reg_read16(addr, T74_REG_STATUS0, &dummy);
				(void)amp_reg_write16(addr, T74_REG_IRQ_CLEAR, 0xffffu);
			}
		}
	}
	for (unsigned ch = 0; ch < 2; ch++) {
		if (!enabled[ch]) {
			continue;
		}
		bool reached = ok[ch] && state[ch] >= (want_amp[ch] ? 9u : 6u);
		ok[ch] = reached;
		if (!reached || !first_readback_done) {
			t74_readback(ch, reached ? (want_amp[ch] ? "operating" : "standby") : "not operating");
		}
	}
	if (ok[0] && ok[1]) {
		first_readback_done = true;
	}
	*zero_out = ok[0];
	*one_out = ok[1];
	return ok[0] && ok[1];
}

static bool
waffle_amp_probe(void)
{
	uint32_t asked = 2; /* preload both profiles while AMPE is off */
	char responding[96];
	int pos = 0;

	PE_parse_boot_argn("waffle_amp", &asked, sizeof(asked));
	gpio_init_once();
	amp_ensure_ldo();
	for (unsigned ch = 0; ch < 2; ch++) {
		gpio_push_pull(waffle_amp_rst[ch], true);
	}
	delay_for_interval(2, NSEC_PER_MSEC);
	for (unsigned ch = 0; ch < 2; ch++) {
		gpio_push_pull(waffle_amp_rst[ch], false);
	}
	delay_for_interval(5, NSEC_PER_MSEC);
	tfa_rst_deassert_high = false;

	amp_bus_online = i2c_bus_recover_and_check();
	say("waffle: hub I2C SE7 (SDA GPIO78=%u, SCL GPIO79=%u), ldob15 %s, bus %s\n", gpio_in(PIN_SDA),
	    gpio_in(PIN_SCL), amp_ldo_voted ? "on" : "NOT on", amp_bus_online ? "free" : "held");
	if (!amp_bus_online) {
		return false;
	}
	for (uint8_t a = 0x08; a < 0x78 && pos < (int)sizeof(responding) - 8; a++) {
		if (annibale_i2c_xfer(a, NULL, 0, NULL, 0)) {
			pos += snprintf(responding + pos, sizeof(responding) - (size_t)pos, " %#x", a);
		}
	}
	responding[pos] = '\0';
	say("waffle: I2C scan:%s\n", pos > 0 ? responding : " nothing answers");

	for (unsigned ch = 0; ch < 2; ch++) {
		uint8_t addr = waffle_amp_addr[ch];

		waffle_amp_found[ch] = amp_reg_read16(addr, T74_REG_REV, &waffle_amp_rev[ch]) &&
		    (waffle_amp_rev[ch] & 0xff) == 0x74;
		say("waffle: %#x (channel %u, reset GPIO%u): revision %#x%s\n", addr, ch, waffle_amp_rst[ch],
		    waffle_amp_rev[ch], waffle_amp_found[ch] ? ", a TFA9874" : ", not a TFA9874");
	}
	if (!waffle_amp_found[0] || !waffle_amp_found[1]) {
		return false;
	}
	detected_amp = AMP_TYPE_TFA986X;        /* (only so that the K90's checks see an amplifier) */
	annibale_guard_pcm_volume();
	addr_top = WAFFLE_AMP_ADDR0;
	addr_bot = WAFFLE_AMP_ADDR1;
	if (asked >= 2) {
		for (unsigned ch = 0; ch < 2; ch++) {
			bool ok = t74_configure(ch);

			say("waffle: %#x: cold configuration %s\n", waffle_amp_addr[ch], ok ? "written" : "FAILED");
			t74_readback(ch, "configured, powered down");
		}
	}
	for (unsigned ch = 0; ch < 2; ch++) {
		if (!t74_powerdown(ch)) {
			say("waffle: %#x: did not reach powerdown\n", waffle_amp_addr[ch]);
		}
	}
	power_state = AMP_POWER_OFF;
	return true;
}

static bool
waffle_amp_power(bool on)
{
	bool receiver = amp_route == ANNIBALE_AUDIO_ROUTE_RECEIVER;

	if (!waffle_amp_found[0] || !waffle_amp_found[1]) {
		return false;
	}
	if (power_state == (on ? AMP_POWER_ON : AMP_POWER_OFF)) {
		return true;
	}
	if (on) {
		bool zero = false, one = false;
		(void)t74_start_pair(&zero, &one);

		if (!zero || !one) {
			bool off0 = t74_powerdown(0), off1 = t74_powerdown(1);
			power_state = off0 && off1 ? AMP_POWER_OFF : AMP_POWER_UNKNOWN;
			say("waffle: amplifier start failed (0x34 %d, 0x35 %d, route %s)\n",
			    zero, one, receiver ? "receiver" : "speaker");
			return false;
		}
		power_state = AMP_POWER_ON;
		say("waffle: %s operating (route %s, muted %d)\n",
		    receiver ? "top receiver (0x34)" : "both amplifiers",
		    receiver ? "receiver" : "speaker", current_muted);
	} else {
		if (t74_channel_enabled(0)) {
			t74_readback_tdm(0, "before powerdown");
		}
		if (t74_channel_enabled(1)) {
			t74_readback_tdm(1, "before powerdown");
		}
		bool zero = t74_powerdown(0), one = t74_powerdown(1);

		power_state = zero && one ? AMP_POWER_OFF : AMP_POWER_UNKNOWN;
		say("waffle: amplifiers powered down (0x34 %d, 0x35 %d)\n", zero, one);
		return zero && one;
	}
	return true;
}

static void
waffle_amp_set_volume(uint32_t below_eighths_db, bool muted)
{
	current_below_eighths = below_eighths_db;
	current_muted = muted;
	/*
	 * The level and the mute are the guard's, in the samples and without a step. AMPE and the analog gain
	 * are not touched while the amplifiers run: iOS sets the volume twice at every change of ringtone, and
	 * switching the output stage each time was heard (R21). Avoid bit-bang I2C readback here too: it stalls
	 * reach_feeder_thread for ~25-30 ms per call during playback (R25c already proved 0x22=0x047c, 0x10=0x0016).
	 */
}

static void
waffle_amp_status(const char *when)
{
	say("waffle: status (%s): power %d, route %s, bus %d, 0x34 rev %#x%s, 0x35 rev %#x%s\n", when, power_state,
	    amp_route == ANNIBALE_AUDIO_ROUTE_RECEIVER ? "receiver" : "speaker",
	    amp_bus_online, waffle_amp_rev[0], waffle_amp_configured[0] ? " configured" : "",
	    waffle_amp_rev[1], waffle_amp_configured[1] ? " configured" : "");
	if (power_state == AMP_POWER_ON) {
		if (t74_channel_enabled(0)) {
			t74_readback_tdm(0, when);
		}
		if (t74_channel_enabled(1)) {
			t74_readback_tdm(1, when);
		}
	}
}
