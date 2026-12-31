/*
 * OnePlus 12 (waffle, SM8650 / "pineapple") Iris VPU v3.3 platform bring-up.
 *
 * Verified against OnePlus 12 live-dts.txt, stock msm_video.ko (pineapple_data /
 * iris33_ops), dmesg-coloros.txt, mainline Linux drivers/clk/qcom/gcc-sm8650.c,
 * drivers/clk/qcom/videocc-sm8550.c (qcom,sm8650-videocc), and
 * drivers/media/platform/qcom/iris/{iris_platform_vpu3x.c,iris_vpu3x.c}.
 *
 * Boot-arg gating (default OFF on waffle for boot safety):
 *   waffle_iris=0       disabled (default): zero MMIO, no /dev/annibale-iris
 *   waffle_iris=1       stage-1 safe probe: GCC/VIDEO_CC/PLL0/GDSC/MMIO version
 *                       readback + vpu33_4v.mbn presence/MBN check, then power off
 *   waffle_iris=2       full bring-up: /dev/annibale-iris + SMMU (3 dev pages) +
 *                       PAS 9 into video_region@0x9bb00000 + VPU33 presets +
 *                       HFI Gen2 SYS_INIT & HFI_PROP_IMAGE_VERSION handshake
 * Optional modifiers (waffle only):
 *   waffle_iris_lazy=1  in waffle_iris=2, defer HW bring-up to first OPEN_SESSION
 *   waffle_iris_bcm=1   issue optional RPMh MM0/SH0/MC0/CN0 interconnect votes
 *   iris_hw=0           force-disable hardware bring-up (matches K90)
 */
#if !defined(ANNIBALE_IRIS_HOST_TEST) || defined(ANNIBALE_IRIS_WAFFLE_TEST)

#ifdef ANNIBALE_IRIS_HOST_TEST
#define WAFFLE_IRIS_DSB()               __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define WAFFLE_IRIS_VFS_READY()         (true)
#else
#define WAFFLE_IRIS_DSB()               __asm__ volatile("dsb sy" ::: "memory")
#define WAFFLE_IRIS_VFS_READY()         (rootvnode != NULLVP)
extern kern_return_t thread_terminate(thread_t thread);
extern vnode_t rootvnode;
#endif

#include "annibale_waffle_iris_regs.inc"

static uint32_t g_waffle_iris_bcm = 0u;
static uint32_t g_waffle_iris_lazy = 0u;
static bool     g_waffle_iris_probe_done = false;
static char     g_waffle_iris_fw_version[128];

uint32_t
waffle_iris_boot_mode(void)
{
	if (!g_iris.waffle_mode_parsed) {
		uint32_t mode = 0u;
		uint32_t bcm = 0u;
		uint32_t lazy = 0u;
		(void)PE_parse_boot_argn("waffle_iris", &mode, sizeof(mode));
		(void)PE_parse_boot_argn("waffle_iris_bcm", &bcm, sizeof(bcm));
		(void)PE_parse_boot_argn("waffle_iris_lazy", &lazy, sizeof(lazy));
		g_iris.waffle_mode = mode;
		g_waffle_iris_bcm = bcm;
		g_waffle_iris_lazy = lazy;
		g_iris.waffle_mode_parsed = true;
	}
	return g_iris.waffle_mode;
}

static bool
waffle_iris_map_apertures(void)
{
	if (g_iris.gcc == 0) {
		g_iris.gcc = ml_io_map(IRIS_GCC_PHYS, IRIS_GCC_SIZE);
	}
	if (g_iris.vidcc == 0) {
		g_iris.vidcc = ml_io_map(IRIS_VIDCC_PHYS, IRIS_VIDCC_SIZE);
	}
	if (g_iris.mmio == 0) {
		g_iris.mmio = ml_io_map(IRIS_MMIO_PHYS, IRIS_MMIO_SIZE);
	}
	if (g_iris.gcc == 0 || g_iris.vidcc == 0 || g_iris.mmio == 0) {
		iris_say("waffle mapping failed gcc=%u vidcc=%u mmio=%u\n",
		    (unsigned)(g_iris.gcc != 0), (unsigned)(g_iris.vidcc != 0),
		    (unsigned)(g_iris.mmio != 0));
		return false;
	}
	return true;
}

static bool
waffle_iris_pulse_ares(vm_offset_t base, uint32_t off, uint32_t delay_us)
{
	uint32_t v = mmio_r32(base, off);
	if (v == UINT32_MAX) {
		iris_say("waffle ARES +%#x invalid readback\n", off);
		return false;
	}
	mmio_w32(base, off, v | WAFFLE_CBCR_ARES_BIT);
	iris_sleep_us(delay_us);
	mmio_w32(base, off, v & ~WAFFLE_CBCR_ARES_BIT);
	return true;
}

static bool
waffle_iris_pll0_enable(void)
{
	uint32_t mode = mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_MODE);
	uint32_t opmode = mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_OPMODE);
	uint32_t user = mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_USER_CTL);

	if (mode == UINT32_MAX || opmode == UINT32_MAX || user == UINT32_MAX) {
		iris_say("waffle PLL0 invalid register read (mode=%#x op=%#x user=%#x)\n",
		    mode, opmode, user);
		return false;
	}
	if ((mode & WAFFLE_PLL_OUTCTRL) != 0u && (opmode & 1u) != 0u &&
	    (mode & WAFFLE_PLL_LOCK_DET) != 0u) {
		iris_say("waffle PLL0 already locked (mode=%#x l=%#x alpha=%#x)\n",
		    mode, mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_L_VAL),
		    mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_ALPHA_VAL));
		return true;
	}
	if ((user & WAFFLE_PLL_VOTE_RUN) != 0u) {
		for (uint32_t i = 0; i < 1000u; i++) {
			if ((mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_MODE) & WAFFLE_PLL_LOCK_DET) != 0u) {
				return true;
			}
			iris_sleep_us(5);
		}
		iris_say("waffle PLL0 FSM vote lock timeout (mode=%#x)\n",
		    mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_MODE));
		return false;
	}

	/* clk_lucid_ole_pll_configure + alpha_pll_lucid_evo_enable */
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_MODE, mode & ~WAFFLE_PLL_OUTCTRL);
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_OPMODE, 0u);
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_L_VAL, WAFFLE_PLL0_L_VAL_CFG);
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_ALPHA_VAL, WAFFLE_PLL0_ALPHA_CFG);
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_CONFIG_CTL, WAFFLE_PLL0_CONFIG_CTL_CFG);
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_CONFIG_CTL_U, WAFFLE_PLL0_CONFIG_CTL_U_CFG);
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_CONFIG_CTL_U1, WAFFLE_PLL0_CONFIG_CTL_U1_CFG);
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_USER_CTL, WAFFLE_PLL0_USER_CTL_CFG);
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_USER_CTL_U, WAFFLE_PLL0_USER_CTL_U_CFG);
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_TEST_CTL, WAFFLE_PLL0_TEST_CTL_CFG);
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_TEST_CTL_U, WAFFLE_PLL0_TEST_CTL_U_CFG);
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_TEST_CTL_U1, WAFFLE_PLL0_TEST_CTL_U1_CFG);
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_TEST_CTL_U2, WAFFLE_PLL0_TEST_CTL_U2_CFG);

	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_MODE, (mode & ~WAFFLE_PLL_OUTCTRL) | WAFFLE_PLL_RESET_N);
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_OPMODE, 1u);

	bool locked = false;
	for (uint32_t i = 0; i < 1000u; i++) {
		uint32_t m = mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_MODE);
		if (m != UINT32_MAX && (m & WAFFLE_PLL_LOCK_DET) != 0u) {
			locked = true;
			break;
		}
		iris_sleep_us(5);
	}
	if (!locked) {
		iris_say("waffle PLL0 lock timeout (mode=%#x state=%#x)\n",
		    mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_MODE),
		    mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_STATE));
		return false;
	}

	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_USER_CTL,
	    mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_USER_CTL) | WAFFLE_PLL_OUT_MASK);
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_MODE,
	    mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_MODE) | WAFFLE_PLL_OUTCTRL);
	return true;
}

static bool
waffle_iris_rcgr_switch_pll0(void)
{
	/* src=1 (video_cc_pll0_out_main), hid_div=1 (588 MHz -> /3 RO div = 196 MHz) */
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_MVS0_CFG_RCGR, 0x101u);
	uint32_t cmd = mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_MVS0_CMD_RCGR);
	if (cmd == UINT32_MAX) {
		return false;
	}
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_MVS0_CMD_RCGR, cmd | 1u);
	for (uint32_t i = 0; i < 1000u; i++) {
		uint32_t v = mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_MVS0_CMD_RCGR);
		if (v != UINT32_MAX && (v & 1u) == 0u) {
			return true;
		}
		iris_sleep_us(2);
	}
	iris_say("waffle MVS0 RCG update timeout (cmd=%#x cfg=%#x)\n",
	    mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_MVS0_CMD_RCGR),
	    mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_MVS0_CFG_RCGR));
	return false;
}

static void
waffle_iris_clocks_teardown_basic(void)
{
	if (g_iris.vidcc != 0) {
		uint32_t v = mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_MVS0_CBCR);
		if (v != UINT32_MAX) {
			mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_MVS0_CBCR, v & ~1u);
		}
		(void)iris_return_collapse(WAFFLE_VIDCC_MVS0_GDSCR);

		v = mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_MVS0C_CBCR);
		if (v != UINT32_MAX) {
			mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_MVS0C_CBCR, v & ~1u);
		}
		(void)iris_return_collapse(WAFFLE_VIDCC_MVS0C_GDSCR);
	}
	if (g_iris.gcc != 0) {
		uint32_t v = mmio_r32(g_iris.gcc, WAFFLE_GCC_VIDEO_AXI0_CBCR);
		if (v != UINT32_MAX) {
			mmio_w32(g_iris.gcc, WAFFLE_GCC_VIDEO_AXI0_CBCR, v & ~1u);
		}
	}
}

static bool
waffle_iris_power_and_clocks(void)
{
	bool mmcx_ok = annibale_rpmh_arc_vote("mmcx.lvl", ANNIBALE_RPMPD_LEVEL_NOM);
	bool mxc_ok = annibale_rpmh_arc_vote("mxc.lvl", ANNIBALE_RPMPD_LEVEL_NOM);
	iris_say("waffle RPMh votes mmcx=%u mxc=%u bcm=%u\n",
	    (unsigned)mmcx_ok, (unsigned)mxc_ok, g_waffle_iris_bcm);
	if (!mmcx_ok || !mxc_ok) {
		return false;
	}
	if (g_waffle_iris_bcm != 0u) {
		(void)annibale_rpmh_bcm_vote("MM0", 1600ULL * 1000000ULL, 0u);
		(void)annibale_rpmh_bcm_vote("SH0", 1600ULL * 1000000ULL, 0u);
		(void)annibale_rpmh_bcm_vote("MC0", 1600ULL * 1000000ULL, 0u);
		(void)annibale_rpmh_bcm_vote("CN0", 100ULL * 1000000ULL, 0u);
	}

	if (!waffle_iris_map_apertures()) {
		return false;
	}

	/* GCC video AHB (fixed enable) and XO (0x32030 on SM8650) */
	if (!iris_enable_cbcr(g_iris.gcc, WAFFLE_GCC_VIDEO_AHB_CBCR, false) ||
	    !iris_enable_cbcr(g_iris.gcc, WAFFLE_GCC_VIDEO_XO_CBCR, true)) {
		return false;
	}

	/* VIDEO_CC critical branches (videocc-sm8550.c video_cc_sm8650_critical_cbcrs) */
	if (!iris_enable_cbcr(g_iris.vidcc, WAFFLE_VIDCC_AHB_CBCR, true)) {
		return false;
	}
	iris_rcgr_enable_xo(g_iris.vidcc, WAFFLE_VIDCC_XO_CMD_RCGR, WAFFLE_VIDCC_XO_CFG_RCGR);
	if (!iris_enable_cbcr(g_iris.vidcc, WAFFLE_VIDCC_XO_CBCR, true) ||
	    !iris_enable_cbcr(g_iris.vidcc, WAFFLE_VIDCC_SLEEP_CBCR, true)) {
		return false;
	}

	/* Controller power domain MVS0C (0x804c) */
	if (!iris_enable_gdsc(g_iris.vidcc, WAFFLE_VIDCC_MVS0C_GDSCR, "waffle-mvs0c")) {
		return false;
	}

	/* Lucid Ole PLL0 @ 588 MHz + MVS0 RCG (mvs0_div/mvs0c_div2 are RO hardware dividers) */
	if (!waffle_iris_pll0_enable() || !waffle_iris_rcgr_switch_pll0()) {
		waffle_iris_clocks_teardown_basic();
		return false;
	}
	iris_say("waffle VIDEO_CC RO dividers mvs0=%#x mvs0c_div2=%#x\n",
	    mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_MVS0_DIV_CDIVR),
	    mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_MVS0C_DIV2_CDIVR));

	/* SM8650 controller bulk reset ("bus" = AXI0_CLK_ARES, "core" = MVS0C_CLK_ARES) */
	if (!waffle_iris_pulse_ares(g_iris.gcc, WAFFLE_GCC_VIDEO_AXI0_CBCR, 1000u) ||
	    !waffle_iris_pulse_ares(g_iris.vidcc, WAFFLE_VIDCC_MVS0C_CBCR, 1000u)) {
		waffle_iris_clocks_teardown_basic();
		return false;
	}

	/* Enable AXI0 (BRANCH_HALT_SKIP) and MVS0C (BRANCH_HALT) controller clocks */
	if (!iris_enable_cbcr(g_iris.gcc, WAFFLE_GCC_VIDEO_AXI0_CBCR, false) ||
	    !iris_enable_cbcr(g_iris.vidcc, WAFFLE_VIDCC_MVS0C_CBCR, true)) {
		waffle_iris_clocks_teardown_basic();
		return false;
	}
	(void)iris_enable_cbcr(g_iris.vidcc, WAFFLE_VIDCC_MVS0C_SHIFT_CBCR, false);

	/* Core hardware power domain MVS0 (0x80a4) and HWCG branch MVS0_CBCR (0x80b8) */
	if (!iris_enable_gdsc(g_iris.vidcc, WAFFLE_VIDCC_MVS0_GDSCR, "waffle-mvs0") ||
	    !iris_enable_cbcr(g_iris.vidcc, WAFFLE_VIDCC_MVS0_CBCR, false)) {
		waffle_iris_clocks_teardown_basic();
		return false;
	}
	(void)iris_enable_cbcr(g_iris.vidcc, WAFFLE_VIDCC_MVS0_SHIFT_CBCR, false);

	uint32_t hw_ver = mmio_r32(g_iris.mmio, WAFFLE_VPU_HW_VERSION);
	if (hw_ver == UINT32_MAX) {
		iris_say("waffle VPU33 WRAPPER_HW_VERSION invalid (%#x)\n", hw_ver);
		waffle_iris_clocks_teardown_basic();
		return false;
	}
	g_iris.hw_version = hw_ver;
	iris_say("waffle VPU33 WRAPPER_HW_VERSION=%#x (major=%u minor=%u step=%u)\n",
	    hw_ver, (hw_ver >> 28) & 0xfu, (hw_ver >> 16) & 0xfffu, hw_ver & 0xffffu);
	return true;
}

static const uint8_t *
waffle_iris_try_load_fw_name(const char *name, const char *vfs_primary, const char *vfs_secondary,
    uint64_t *size_out, const char **source_out, uint64_t *alloc_out)
{
	uint64_t sz = 0;
	int disk = 0;
	const uint8_t *data = NULL;

	*alloc_out = 0;
	data = annibale_image_file("fw", name, &sz, &disk);
	if (data != NULL) {
		*size_out = sz;
		*source_out = "ramdisk";
		return data;
	}
	if (WAFFLE_IRIS_VFS_READY()) {
		data = iris_vfs_read_fw(vfs_primary, &sz);
		if (data != NULL) {
			*size_out = sz;
			*alloc_out = sz;
			*source_out = vfs_primary;
			return data;
		}
		data = iris_vfs_read_fw(vfs_secondary, &sz);
		if (data != NULL) {
			*size_out = sz;
			*alloc_out = sz;
			*source_out = vfs_secondary;
			return data;
		}
	}
	if (annibale_ufs_fat16_fw_read(name, &sz, NULL, 0) &&
	    sz >= 4096u && sz <= WAFFLE_IRIS_VIDEO_MEM_SIZE) {
		uint64_t alloc_sz = sz;
		uint8_t *buf = kalloc_data((size_t)alloc_sz, Z_WAITOK | Z_ZERO);
		if (buf != NULL) {
			uint64_t read_sz = alloc_sz;
			if (annibale_ufs_fat16_fw_read(name, &read_sz, buf, alloc_sz) &&
			    read_sz >= 4096u && read_sz <= alloc_sz) {
				if (g_iris.fw_vfs_buf != NULL && g_iris.fw_vfs_buf_size != 0) {
					kfree_data(g_iris.fw_vfs_buf, g_iris.fw_vfs_buf_size);
				}
				g_iris.fw_vfs_buf = buf;
				g_iris.fw_vfs_buf_size = (size_t)alloc_sz;
				*size_out = read_sz;
				*alloc_out = alloc_sz;
				*source_out = "ufs-fat16";
				return buf;
			}
			kfree_data(buf, (size_t)alloc_sz);
		}
	}
	return NULL;
}

bool
waffle_iris_hw_probe_firmware(void)
{
	static const struct {
		const char *name;
		const char *vfs1;
		const char *vfs2;
	} candidates[] = {
		{ "vpu33_4v.mbn", "/annibale/fw/vpu33_4v.mbn", "/private/var/firmware/vpu33_4v.mbn" },
		{ "vpu33_p4.mbn", "/annibale/fw/vpu33_p4.mbn", "/private/var/firmware/vpu33_p4.mbn" },
	};

	if (g_iris.fw_present && g_iris.fw_data != NULL) {
		return true;
	}

	for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
		struct iris_mbn_image img;
		uint64_t sz = 0, alloc_sz = 0;
		const char *src = "none";
		const uint8_t *data = waffle_iris_try_load_fw_name(
		    candidates[i].name, candidates[i].vfs1, candidates[i].vfs2,
		    &sz, &src, &alloc_sz);
		if (data == NULL) {
			continue;
		}
		if (iris_mbn_parse(data, (size_t)sz, &img) &&
		    img.total_mem_size <= WAFFLE_IRIS_VIDEO_MEM_SIZE) {
			g_iris.fw_data = data;
			g_iris.fw_size = (uint32_t)sz;
			g_iris.fw_present = true;
			g_iris.fw_checked = true;
			iris_say("waffle loaded %s via %s (file=%llu bytes, segs=%u, span=%#x)\n",
			    candidates[i].name, src, (unsigned long long)sz,
			    img.seg_count, img.total_mem_size);
			return true;
		}
		iris_say("waffle firmware %s via %s invalid MBN (sz=%llu)\n",
		    candidates[i].name, src, (unsigned long long)sz);
		if (g_iris.fw_vfs_buf != NULL && (const uint8_t *)g_iris.fw_vfs_buf == data && alloc_sz != 0) {
			kfree_data(g_iris.fw_vfs_buf, (size_t)alloc_sz);
			g_iris.fw_vfs_buf = NULL;
			g_iris.fw_vfs_buf_size = 0;
		}
	}

	/* Do not permanently latch fw_checked on early miss before rootfs/UFS mounts. */
	if (!g_iris.fw_checked) {
		g_iris.fw_checked = true;
		iris_say("waffle vpu33_4v.mbn / vpu33_p4.mbn not yet available\n");
	}
	return false;
}

static bool
waffle_iris_carveout_write(uint64_t phys, const uint8_t *src, uint32_t len, bool zero_fill)
{
	if (len == 0u) {
		return true;
	}
	if (!zero_fill && src == NULL) {
		return false;
	}
	if (phys < WAFFLE_IRIS_VIDEO_MEM_PHYS ||
	    phys > WAFFLE_IRIS_VIDEO_MEM_PHYS + WAFFLE_IRIS_VIDEO_MEM_SIZE ||
	    len > (WAFFLE_IRIS_VIDEO_MEM_PHYS + WAFFLE_IRIS_VIDEO_MEM_SIZE) - phys) {
		return false;
	}

	uint32_t done = 0;
	while (done < len) {
		uint32_t chunk = len - done;
		if (chunk > WAFFLE_IRIS_CARVEOUT_CHUNK) {
			chunk = WAFFLE_IRIS_CARVEOUT_CHUNK;
		}
		uint64_t cur_pa = phys + done;
		uint64_t pa_start = cur_pa & ~(uint64_t)PAGE_MASK;
		uint64_t pa_end = (cur_pa + chunk + (uint64_t)PAGE_MASK) & ~(uint64_t)PAGE_MASK;
		vm_size_t map_sz = (vm_size_t)(pa_end - pa_start);
		uint64_t va_off = cur_pa - pa_start;
		if (pa_end <= pa_start || (uint64_t)map_sz != (pa_end - pa_start)) {
			return false;
		}
		vm_offset_t va = ml_io_map_unmappable((vm_offset_t)pa_start, map_sz, VM_WIMG_WCOMB);
		if (va == 0) {
			iris_say("waffle PAS 9 carveout map failed pa=%#llx sz=%#llx\n",
			    (unsigned long long)pa_start, (unsigned long long)map_sz);
			return false;
		}
		volatile uint8_t *dst = (volatile uint8_t *)(va + va_off);
		uint32_t j = 0;
		if (zero_fill) {
			while (j < chunk && (((uintptr_t)(dst + j)) & 7UL) != 0) {
				dst[j++] = 0;
			}
			while (j + 8u <= chunk) {
				*(volatile uint64_t *)(dst + j) = 0ULL;
				j += 8u;
			}
			while (j < chunk) {
				dst[j++] = 0;
			}
		} else {
			const uint8_t *sp = src + done;
			while (j < chunk && (((uintptr_t)(dst + j)) & 7UL) != 0) {
				dst[j] = sp[j];
				j++;
			}
			while (j + 8u <= chunk) {
				uint64_t w;
				memcpy(&w, sp + j, sizeof(w));
				*(volatile uint64_t *)(dst + j) = w;
				j += 8u;
			}
			while (j < chunk) {
				dst[j] = sp[j];
				j++;
			}
		}
		WAFFLE_IRIS_DSB();
		ml_io_unmap(va, map_sz);
		done += chunk;
	}
	return true;
}

static bool
waffle_iris_pas_authenticate(void)
{
	struct iris_mbn_image img;

	if (g_iris.pas_authed) {
		return true;
	}
	if (!waffle_iris_hw_probe_firmware() || !iris_mbn_parse(g_iris.fw_data, g_iris.fw_size, &img)) {
		return false;
	}
	if (img.total_mem_size == 0u || img.total_mem_size > WAFFLE_IRIS_VIDEO_MEM_SIZE) {
		iris_say("waffle MBN span %#x exceeds video_region@9bb00000 (%#x)\n",
		    img.total_mem_size, WAFFLE_IRIS_VIDEO_MEM_SIZE);
		return false;
	}

	uint32_t alloc_sz = (uint32_t)(PAGE_SIZE >= IRIS_MBN_META_MAX ? PAGE_SIZE : 0x10000u);
	if (g_iris.pas_meta == 0 && kmem_alloc(kernel_map, &g_iris.pas_meta, alloc_sz,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_BSD) != KERN_SUCCESS) {
		return false;
	}

	vm_offset_t meta_va = 0;
	uint64_t meta_pa = 0;
	for (uint32_t off = 0; off + IRIS_MBN_META_MAX <= alloc_sz; off += 4096u) {
		uint64_t p0 = kvtophys(g_iris.pas_meta + off);
		bool contig = (p0 != 0 && (p0 & 0xfffULL) == 0);
		for (uint32_t p = 4096u; contig && p < IRIS_MBN_META_MAX; p += 4096u) {
			if (kvtophys(g_iris.pas_meta + off + p) != p0 + p) {
				contig = false;
			}
		}
		if (contig) {
			meta_va = g_iris.pas_meta + off;
			meta_pa = p0;
			break;
		}
	}
	if (meta_pa == 0) {
		return false;
	}

	memset((void *)meta_va, 0, IRIS_MBN_META_MAX);
	memcpy((void *)meta_va, g_iris.fw_data, img.header_size);
	memcpy((void *)(meta_va + img.header_size), g_iris.fw_data + img.hash_off, img.hash_size);
	iris_cache_clean_inval((const void *)meta_va, IRIS_MBN_META_MAX);

	uint64_t ans = ~0ULL;
	iris_say("waffle PAS 9 INIT_IMAGE begin (meta_pa=%#llx hdr=%u hash=%u)\n",
	    (unsigned long long)meta_pa, img.header_size, img.hash_size);
	int32_t st = adreno8_scm_call(0x42000201ULL, 0x82ULL, IRIS_PAS_ID, meta_pa, 0, 0, &ans);
	iris_say("waffle PAS 9 INIT_IMAGE 0x82: st=%d ans=%#llx\n", st, (unsigned long long)ans);
	if (st != 0 || ans != 0) {
		st = adreno8_scm_call(0x42000201ULL, 0x22ULL, IRIS_PAS_ID, meta_pa, 0, 0, &ans);
		iris_say("waffle PAS 9 INIT_IMAGE 0x22: st=%d ans=%#llx\n", st, (unsigned long long)ans);
	}
	if (st != 0 || ans != 0) {
		iris_say("waffle PAS 9 INIT_IMAGE failed: st=%d ans=%#llx\n",
		    st, (unsigned long long)ans);
		return false;
	}
	iris_say("waffle PAS 9 MEM_SETUP begin (pa=%#llx size=%#x)\n",
	    (unsigned long long)WAFFLE_IRIS_VIDEO_MEM_PHYS, img.total_mem_size);
	if (!iris_pas_call(0x42000202ULL, 3ULL, WAFFLE_IRIS_VIDEO_MEM_PHYS, img.total_mem_size)) {
		iris_say("waffle PAS 9 MEM_SETUP failed\n");
		return false;
	}
	iris_say("waffle PAS 9 copying %u segments (%#x bytes)\n", img.seg_count, img.total_mem_size);

	for (uint32_t i = 0; i < img.seg_count; i++) {
		const struct iris_mbn_seg *s = &img.segs[i];
		if (s->paddr < img.min_paddr || s->paddr - img.min_paddr > img.total_mem_size ||
		    s->mem_sz > img.total_mem_size - (uint32_t)(s->paddr - img.min_paddr)) {
			iris_say("waffle PAS 9 segment %u out of bounds\n", i);
			return false;
		}
		uint64_t seg_pa = WAFFLE_IRIS_VIDEO_MEM_PHYS + (s->paddr - img.min_paddr);
		if (!waffle_iris_carveout_write(seg_pa, g_iris.fw_data + s->file_off, s->file_sz, false)) {
			iris_say("waffle PAS 9 segment %u data copy failed\n", i);
			return false;
		}
		if (s->mem_sz > s->file_sz &&
		    !waffle_iris_carveout_write(seg_pa + s->file_sz, NULL, s->mem_sz - s->file_sz, true)) {
			iris_say("waffle PAS 9 segment %u zero fill failed\n", i);
			return false;
		}
	}
	iris_say("waffle PAS 9 segments copied; AUTH_AND_RESET begin\n");

	/* Latch shutdown requirement before AUTH_AND_RESET starts Xtensa firmware. */
	g_iris.pas_shutdown_required = true;
	g_iris.dma_shutdown_unconfirmed = true;
	WAFFLE_IRIS_DSB();
	if (!iris_pas_call(0x42000205ULL, 1ULL, 0, 0)) {
		iris_say("waffle PAS 9 AUTH_AND_RESET failed\n");
		return false;
	}
	iris_say("waffle PAS 9 AUTH_AND_RESET ok; tz_cp_config_vpu3 begin\n");

	/* SM8650 CP non-pixel range (tz_cp_config_vpu3: [0x01000000, +0x24800000)) */
	uint64_t mp_ans = 0;
	int32_t mp_st = adreno8_scm_call(0x42000c08ULL, 4ULL, 0, 0x25800000ULL, 0x01000000ULL, 0x24800000ULL, &mp_ans);
	iris_say("waffle PAS 9 tz_cp_config_vpu3: st=%d ans=%#llx\n", mp_st, (unsigned long long)mp_ans);

	g_iris.pas_authed = true;
	iris_say("waffle PAS 9 authentication succeeded at %#llx (%u segments, %#x bytes)\n",
	    (unsigned long long)WAFFLE_IRIS_VIDEO_MEM_PHYS, img.seg_count, img.total_mem_size);
	return true;
}

static bool
waffle_iris_hfi_get_image_version(char *out_buf, size_t out_cap)
{
	if (g_iris.uc_region.kva == 0 || g_iris.mmio == 0 || out_buf == NULL || out_cap < 2u) {
		return false;
	}
	out_buf[0] = '\0';

	/* Build HFI_PROP_IMAGE_VERSION GET_PROPERTY system message in CMDQ */
	struct {
		struct hfi_header hdr;
		struct hfi_packet pkt;
	} __attribute__((packed)) req;
	memset(&req, 0, sizeof(req));
	req.hdr.size = (uint32_t)sizeof(req);
	req.hdr.session_id = 0u;
	req.hdr.header_id = ++g_iris.next_header_id;
	req.hdr.num_packets = 1u;

	uint32_t req_pid = ++g_iris.next_packet_id;
	req.pkt.size = (uint32_t)sizeof(req.pkt);
	req.pkt.type = HFI_PROP_IMAGE_VERSION;
	req.pkt.flags = HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_RESPONSE_REQUIRED |
	    HFI_HOST_FLAGS_GET_PROPERTY;
	req.pkt.payload_info = HFI_PAYLOAD_NONE;
	req.pkt.port = HFI_PORT_NONE;
	req.pkt.packet_id = req_pid;

	struct hfi_queue_header *cmd_qh = (struct hfi_queue_header *)(g_iris.uc_region.kva + 0x120u);
	volatile uint32_t *cmd_ring = (volatile uint32_t *)(g_iris.uc_region.kva + IRIS_HFI_CMDQ_OFF);
	uint32_t dwords = (uint32_t)(sizeof(req) / 4u);

	iris_uc_sync_if_cached(&g_iris.uc_region, cmd_qh, sizeof(*cmd_qh));
	uint32_t rd = iris_uc_r32(iris_qhdr_read_ptr(cmd_qh));
	uint32_t wr = iris_uc_r32(iris_qhdr_write_ptr(cmd_qh));
	if (rd >= IRIS_HFI_Q_DWORDS || wr >= IRIS_HFI_Q_DWORDS) {
		return false;
	}
	uint32_t free_dw = (rd > wr) ? (rd - wr - 1u) : (IRIS_HFI_Q_DWORDS - (wr - rd) - 1u);
	if (dwords > free_dw) {
		return false;
	}
	const uint8_t *src = (const uint8_t *)&req;
	uint32_t first = IRIS_HFI_Q_DWORDS - wr;
	if (first > dwords) {
		first = dwords;
	}
	iris_uc_write_words(&cmd_ring[wr], src, first);
	iris_uc_sync_if_cached(&g_iris.uc_region, (const void *)&cmd_ring[wr], first * 4u);
	if (dwords > first) {
		iris_uc_write_words(&cmd_ring[0], src + first * 4u, dwords - first);
		iris_uc_sync_if_cached(&g_iris.uc_region, (const void *)&cmd_ring[0], (dwords - first) * 4u);
	}
	iris_uc_w32(iris_qhdr_write_ptr(cmd_qh), (wr + dwords) % IRIS_HFI_Q_DWORDS);
	iris_uc_sync_if_cached(&g_iris.uc_region, cmd_qh, sizeof(*cmd_qh));
	mmio_w32(g_iris.mmio, VPU_HOST2XTENSA_INTR, 1u);

	/* Poll MSGQ for HFI_PROP_IMAGE_VERSION reply */
	struct hfi_queue_header *msg_qh =
	    (struct hfi_queue_header *)(g_iris.uc_region.kva + 0x120u + sizeof(struct hfi_queue_header));
	volatile uint32_t *msg_ring = (volatile uint32_t *)(g_iris.uc_region.kva + IRIS_HFI_MSGQ_OFF);
	uint8_t msg[512];

	for (uint32_t attempt = 0; attempt < 400u; attempt++) {
		uint32_t intr = mmio_r32(g_iris.mmio, VPU_WRAPPER_INTR_STATUS);
		if (intr != 0u && intr != UINT32_MAX) {
			mmio_w32(g_iris.mmio, VPU_WRAPPER_INTR_CLEAR, 1u);
		}
		iris_uc_sync_if_cached(&g_iris.uc_region, msg_qh, sizeof(*msg_qh));
		uint32_t mrd = iris_uc_r32(iris_qhdr_read_ptr(msg_qh));
		uint32_t mwr = iris_uc_r32(iris_qhdr_write_ptr(msg_qh));
		if (mrd != mwr && mrd < IRIS_HFI_Q_DWORDS && mwr < IRIS_HFI_Q_DWORDS) {
			iris_uc_sync_if_cached(&g_iris.uc_region, (const void *)&msg_ring[mrd], 64u);
			uint32_t byte_len = iris_uc_r32(&msg_ring[mrd]);
			uint32_t mdw = iris_align(byte_len, 4u) / 4u;
			uint32_t avail = (mwr >= mrd) ? (mwr - mrd) : (IRIS_HFI_Q_DWORDS - mrd + mwr);
			if (byte_len < sizeof(struct hfi_header) + sizeof(struct hfi_packet) ||
			    mdw > avail || mdw * 4u > sizeof(msg)) {
				iris_uc_w32(iris_qhdr_read_ptr(msg_qh), mwr);
				iris_uc_sync_if_cached(&g_iris.uc_region, msg_qh, sizeof(*msg_qh));
				return false;
			}
			uint32_t mf = IRIS_HFI_Q_DWORDS - mrd;
			if (mf > mdw) {
				mf = mdw;
			}
			iris_uc_sync_if_cached(&g_iris.uc_region, (const void *)&msg_ring[mrd], mf * 4u);
			iris_uc_read_words(msg, &msg_ring[mrd], mf);
			if (mdw > mf) {
				iris_uc_sync_if_cached(&g_iris.uc_region, (const void *)&msg_ring[0], (mdw - mf) * 4u);
				iris_uc_read_words(msg + mf * 4u, &msg_ring[0], mdw - mf);
			}
			iris_uc_w32(iris_qhdr_read_ptr(msg_qh), (mrd + mdw) % IRIS_HFI_Q_DWORDS);
			iris_uc_sync_if_cached(&g_iris.uc_region, msg_qh, sizeof(*msg_qh));

			const struct hfi_header *hdr = (const struct hfi_header *)msg;
			if (hdr->size != mdw * 4u && hdr->size != byte_len) {
				continue;
			}
			uint32_t off = (uint32_t)sizeof(struct hfi_header);
			for (uint32_t p = 0; p < hdr->num_packets && off + sizeof(struct hfi_packet) <= byte_len; p++) {
				const struct hfi_packet *pkt = (const struct hfi_packet *)(msg + off);
				if (pkt->size < sizeof(struct hfi_packet) || pkt->size > byte_len - off) {
					break;
				}
				if (pkt->type == HFI_PROP_IMAGE_VERSION && pkt->size > sizeof(struct hfi_packet)) {
					const uint8_t *payload = msg + off + sizeof(struct hfi_packet);
					uint32_t plen = pkt->size - (uint32_t)sizeof(struct hfi_packet);
					if (plen >= out_cap) {
						plen = (uint32_t)(out_cap - 1u);
					}
					uint32_t out_len = 0u;
					for (uint32_t k = 0; k < plen; k++) {
						uint8_t c = payload[k];
						if (c >= 0x20u && c <= 0x7eu) {
							out_buf[out_len++] = (char)c;
						} else if (c == 0u && out_len > 0u && out_buf[out_len - 1u] != ' ') {
							out_buf[out_len++] = ' ';
						}
					}
					while (out_len > 0u && out_buf[out_len - 1u] == ' ') {
						out_len--;
					}
					out_buf[out_len] = '\0';
					iris_say("waffle HFI firmware version: %s\n",
					    out_len > 0u ? out_buf : "<empty>");
					return out_len > 0u;
				}
				off += pkt->size;
			}
		}
		iris_sleep_us(250);
	}
	iris_say("waffle HFI_PROP_IMAGE_VERSION not returned (non-fatal)\n");
	return false;
}

static void
waffle_iris_log_boot_fault(const char *reason, uint32_t ctrl_status)
{
	uint32_t intr = g_iris.mmio != 0 ? mmio_r32(g_iris.mmio, VPU_WRAPPER_INTR_STATUS) : 0u;
	uint32_t fsr = 0u;
	uint64_t far = 0ULL;
	if (g_iris.smmu != 0 && g_iris.smmu_ready) {
		uint32_t cb_off = (g_iris.smmu_pages + g_iris.smmu_cb) * g_iris.smmu_page;
		fsr = mmio_r32(g_iris.smmu, cb_off + IRIS_CB_FSR);
		uint32_t far_lo = mmio_r32(g_iris.smmu, cb_off + IRIS_CB_FAR_LO);
		uint32_t far_hi = mmio_r32(g_iris.smmu, cb_off + IRIS_CB_FAR_HI);
		far = ((uint64_t)far_hi << 32) | far_lo;
	}
	iris_say("waffle %s: ctrl_status=%#x intr=%#x smmu_fsr=%#x smmu_far=%#llx\n",
	    reason, ctrl_status, intr, fsr, (unsigned long long)far);
}

static bool
waffle_iris_boot_controller(void)
{
	if (!iris_dma_ensure_uncached_mapped(&g_iris.uc_region, IRIS_IOVA_UC_BASE, IRIS_IOVA_UC_SIZE, "uc_region")) {
		return false;
	}
	if (!iris_dma_ensure_uncached_mapped(&g_iris.sfr_region, IRIS_IOVA_SFR_BASE, IRIS_IOVA_SFR_SIZE, "sfr_region")) {
		return false;
	}

	iris_uc_zero32(g_iris.uc_region.kva, g_iris.uc_region.size);
	iris_uc_zero32(g_iris.sfr_region.kva, g_iris.sfr_region.size);

	struct hfi_queue_table_header tbl;
	memset(&tbl, 0, sizeof(tbl));
	tbl.version = 0u;
	tbl.size = 0x1c8u;
	tbl.qhdr0_offset = 0x120u;
	tbl.qhdr_size = (uint32_t)sizeof(struct hfi_queue_header);
	tbl.num_q = 3u;
	tbl.num_active_q = 3u;

	struct hfi_queue_header qhdr[3];
	memset(qhdr, 0, sizeof(qhdr));
	const uint32_t q_starts[3] = {
		IRIS_IOVA_UC_BASE + IRIS_HFI_CMDQ_OFF,
		IRIS_IOVA_UC_BASE + IRIS_HFI_MSGQ_OFF,
		IRIS_IOVA_UC_BASE + IRIS_HFI_DBGQ_OFF,
	};
	for (uint32_t i = 0; i < 3u; i++) {
		qhdr[i].status = 1u;
		qhdr[i].start_addr = q_starts[i];
		qhdr[i].type = 0x01010000u | i;
		qhdr[i].q_size = IRIS_HFI_Q_DWORDS;
		qhdr[i].pkt_size = 0u;
		qhdr[i].rx_wm = 1u;
		qhdr[i].tx_wm = 1u;
		qhdr[i].rx_req = 1u;
		qhdr[i].tx_req = 0u;
	}
	iris_uc_write_words((volatile uint32_t *)g_iris.uc_region.kva, &tbl, (uint32_t)(sizeof(tbl) / 4u));
	iris_uc_write_words((volatile uint32_t *)(g_iris.uc_region.kva + 0x120u), qhdr, (uint32_t)(sizeof(qhdr) / 4u));
	iris_uc_w32((volatile uint32_t *)g_iris.sfr_region.kva, IRIS_IOVA_SFR_SIZE);
	iris_uc_sync_if_cached(&g_iris.uc_region, (const void *)g_iris.uc_region.kva, g_iris.uc_region.size);
	iris_uc_sync_if_cached(&g_iris.sfr_region, (const void *)g_iris.sfr_region.kva, g_iris.sfr_region.size);

	/* Apply pineapple_reg_preset_table (masked write for 0xb0088, direct for QoS/NoC) */
	for (size_t i = 0; i < sizeof(g_waffle_iris_presets) / sizeof(g_waffle_iris_presets[0]); i++) {
		const struct waffle_iris_reg_preset *p = &g_waffle_iris_presets[i];
		if (p->mask == 0xffffffffu) {
			mmio_w32(g_iris.mmio, p->off, p->val);
		} else {
			uint32_t cur = mmio_r32(g_iris.mmio, p->off);
			if (cur == UINT32_MAX) {
				iris_say("waffle preset +%#x invalid readback\n", p->off);
				return false;
			}
			mmio_w32(g_iris.mmio, p->off, (cur & ~p->mask) | (p->val & p->mask));
		}
	}

	uint32_t mask = mmio_r32(g_iris.mmio, VPU_WRAPPER_INTR_MASK);
	if (mask == UINT32_MAX) {
		return false;
	}
	mmio_w32(g_iris.mmio, VPU_WRAPPER_INTR_MASK, mask & ~0xcu);

	/* __boot_firmware_iris33 register programming (note: NO 0xb0078 write, 0x3000 dev region) */
	mmio_w32(g_iris.mmio, VPU_CPU_CS_UC_REGION_ADDR, IRIS_IOVA_UC_BASE);
	mmio_w32(g_iris.mmio, VPU_CPU_CS_UC_REGION_SIZE, IRIS_IOVA_UC_SIZE);
	mmio_w32(g_iris.mmio, VPU_CPU_CS_SCIACMDARG2, IRIS_IOVA_UC_BASE);
	mmio_w32(g_iris.mmio, VPU_CPU_CS_SCIACMDARG1, 1u);
	mmio_w32(g_iris.mmio, VPU_CPU_CS_VCICMDARG0, IRIS_IOVA_DEV_QTIMER);
	mmio_w32(g_iris.mmio, VPU_CPU_CS_VCICMDARG1, WAFFLE_VPU_DEV_REGION_SIZE);
	mmio_w32(g_iris.mmio, VPU_CPU_CS_SFR_ADDR, IRIS_IOVA_SFR_BASE | 1u);
	mmio_w32(g_iris.mmio, VPU_CPU_CS_SCIACMD, 1u);

	for (uint32_t i = 0; i < 2000u; i++) {
		uint32_t st = mmio_r32(g_iris.mmio, VPU_CPU_CS_SCIACMDARG0);
		if (st == UINT32_MAX || (st & 0xeu) != 0u) {
			waffle_iris_log_boot_fault("CTRL_STATUS error", st);
			return false;
		}
		if ((st & 1u) != 0u) {
			mmio_w32(g_iris.mmio, VPU_CPU_CS_H2XSOFTINTEN, 1u);
			mmio_w32(g_iris.mmio, VPU_CPU_CS_X2RPMH, 0u);
			if (!iris_hfi_sys_init()) {
				return false;
			}
			(void)waffle_iris_hfi_get_image_version(
			    g_waffle_iris_fw_version, sizeof(g_waffle_iris_fw_version));
			return true;
		}
		iris_sleep_us(250);
	}
	waffle_iris_log_boot_fault("CTRL_STATUS ready timeout",
	    mmio_r32(g_iris.mmio, VPU_CPU_CS_SCIACMDARG0));
	return false;
}

/*
 * VPU3.3 power-off sequence matching Linux iris_vpu33_power_off_hardware() +
 * iris_vpu33_power_off_controller() and stock msm_video.ko __power_off_iris33_*.
 */
bool
waffle_iris_return_power_off(void)
{
	if (!g_iris.mmio || !g_iris.vidcc || (!g_iris.hw_ready && !g_iris.fault_recovery_pending)) {
		return false;
	}
	/* Confirm power domains and controller clock are awake before reading VPU MMIO */
	if (!iris_return_poll(g_iris.vidcc, WAFFLE_VIDCC_MVS0C_GDSCR + 4u, 1u << 16, 1u << 16, 10, 1) ||
	    !iris_return_poll(g_iris.vidcc, WAFFLE_VIDCC_MVS0_GDSCR + 4u, 1u << 16, 1u << 16, 10, 1) ||
	    !iris_return_poll(g_iris.vidcc, WAFFLE_VIDCC_MVS0C_CBCR, 1u << 31, 0u, 10, 1) ||
	    !iris_return_poll(g_iris.mmio, IRIS35_CORE_POWER_STATUS, 2u, 2u, 10, 1)) {
		return false;
	}

	/* 1. Hardware power-off: ungate core clocks, wait 4 VPP pipes idle, MNoC LPI, AHB bridge */
	uint32_t clock_config = mmio_r32(g_iris.mmio, IRIS35_CORE_CLOCK_CONFIG);
	if (clock_config == UINT32_MAX) {
		return false;
	}
	if (clock_config != 0u) {
		mmio_w32(g_iris.mmio, IRIS35_CORE_CLOCK_CONFIG, 0u);
	}
	if (!iris_return_poll(g_iris.mmio, IRIS35_CORE_CLOCK_CONFIG, UINT32_MAX, 0u, 10, 2)) {
		return false;
	}
	for (unsigned i = 0; i < 4u; i++) {
		if (!iris_return_poll(g_iris.mmio, IRIS35_IDLE_PIPE + 4u * i,
		    IRIS35_PIPE_DMA_IDLE, IRIS35_PIPE_DMA_IDLE, 2000, 11)) {
			return false;
		}
	}
	if (!iris_return_noc(IRIS35_MNOC_REQ, IRIS35_MNOC_STATUS, true)) {
		return false;
	}
	mmio_w32(g_iris.mmio, IRIS35_AHB_BRIDGE_RESET, 3u);
	mmio_w32(g_iris.mmio, IRIS35_AHB_BRIDGE_RESET, 2u);
	mmio_w32(g_iris.mmio, IRIS35_AHB_BRIDGE_RESET, 0u);

	uint32_t mvs0_cbcr = mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_MVS0_CBCR);
	if (mvs0_cbcr != UINT32_MAX) {
		mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_MVS0_CBCR, mvs0_cbcr & ~1u);
	}
	if (!iris_return_collapse(WAFFLE_VIDCC_MVS0_GDSCR)) {
		return false;
	}

	/* 2. Controller power-off: X2RPMH, CPU NoC LPI (no CTL NoC on VPU33), debug bridge */
	mmio_w32(g_iris.mmio, VPU_CPU_CS_X2RPMH, 3u);
	if (!iris_return_noc(IRIS35_CPU_NOC_REQ, IRIS35_CPU_NOC_STATUS, false)) {
		return false;
	}
	mmio_w32(g_iris.mmio, IRIS35_DEBUG_BRIDGE_REQ, 0u);
	if (!iris_return_poll(g_iris.mmio, IRIS35_DEBUG_BRIDGE_STATUS, UINT32_MAX, 0u, 200, 11)) {
		return false;
	}

	/* 3. TZ wrapper clock halt + QNS4PDXFIFO reset pulse */
	mmio_w32(g_iris.mmio, WAFFLE_VPU_TZ_CTL_AXI_CLK_CFG, 3u);
	mmio_w32(g_iris.mmio, WAFFLE_VPU_TZ_QNS4PDXFIFO_RST, 1u);
	mmio_w32(g_iris.mmio, WAFFLE_VPU_TZ_QNS4PDXFIFO_RST, 0u);
	mmio_w32(g_iris.mmio, WAFFLE_VPU_TZ_CTL_AXI_CLK_CFG, 0u);

	/* 4. Pulse bus (AXI0) and core (MVS0C) ARES resets */
	if (g_iris.gcc != 0) {
		(void)waffle_iris_pulse_ares(g_iris.gcc, WAFFLE_GCC_VIDEO_AXI0_CBCR, 1000u);
	}
	(void)waffle_iris_pulse_ares(g_iris.vidcc, WAFFLE_VIDCC_MVS0C_CBCR, 1000u);

	/* 5. MVP NoC halt + SW reset + AON spare bit 1 (preserve CVP) + XO ARES */
	uint32_t noc_clk = mmio_r32(g_iris.mmio, WAFFLE_VPU_AON_MVP_NOC_CLK_CTL);
	uint32_t noc_rst = mmio_r32(g_iris.mmio, WAFFLE_VPU_AON_MVP_NOC_SW_RST);
	uint32_t xo_cbcr = mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_XO_CBCR);
	if (noc_clk == UINT32_MAX || noc_rst == UINT32_MAX || xo_cbcr == UINT32_MAX) {
		return false;
	}
	mmio_w32(g_iris.mmio, WAFFLE_VPU_AON_MVP_NOC_CLK_CTL, noc_clk | 1u);
	mmio_w32(g_iris.mmio, WAFFLE_VPU_AON_MVP_NOC_SW_RST, noc_rst | 1u);
	if (!iris_return_poll(g_iris.mmio, WAFFLE_VPU_AON_SPARE, 1u, 0u, 1000, 50)) {
		return false;
	}
	uint32_t spare = mmio_r32(g_iris.mmio, WAFFLE_VPU_AON_SPARE);
	if (spare == UINT32_MAX) {
		return false;
	}
	mmio_w32(g_iris.mmio, WAFFLE_VPU_AON_SPARE, spare | 2u);
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_XO_CBCR, xo_cbcr | WAFFLE_CBCR_ARES_BIT);
	mmio_w32(g_iris.mmio, WAFFLE_VPU_AON_MVP_NOC_SW_RST, noc_rst & ~1u);
	iris_sleep_us(100);
	mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_XO_CBCR, xo_cbcr & ~WAFFLE_CBCR_ARES_BIT);
	mmio_w32(g_iris.mmio, WAFFLE_VPU_AON_SPARE, 0u);
	mmio_w32(g_iris.mmio, WAFFLE_VPU_AON_MVP_NOC_CLK_CTL, noc_clk & ~1u);

	/* 6. Disable MVS0C clock, collapse MVS0C GDSC, disable GCC AXI0 */
	uint32_t mvs0c_cbcr = mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_MVS0C_CBCR);
	if (mvs0c_cbcr != UINT32_MAX) {
		mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_MVS0C_CBCR, mvs0c_cbcr & ~1u);
	}
	bool collapsed = iris_return_collapse(WAFFLE_VIDCC_MVS0C_GDSCR);
	if (g_iris.gcc != 0) {
		uint32_t axi0 = mmio_r32(g_iris.gcc, WAFFLE_GCC_VIDEO_AXI0_CBCR);
		if (axi0 != UINT32_MAX) {
			mmio_w32(g_iris.gcc, WAFFLE_GCC_VIDEO_AXI0_CBCR, axi0 & ~1u);
		}
	}
	return collapsed;
}

bool
waffle_iris_hw_recover(void)
{
	if (!g_iris.fault_recovery_pending || g_iris.hw_ready) {
		return false;
	}
	if (g_iris.recovery_count >= IRIS_MAX_RECOVERIES) {
		static bool budget_logged = false;
		if (!budget_logged) {
			budget_logged = true;
			iris_say("waffle VPU33 fault recovery budget exhausted (%u/%u); retaining fault state\n",
			    g_iris.recovery_count, IRIS_MAX_RECOVERIES);
		}
		return false;
	}
	for (uint32_t i = 0; i < IRIS_MAX_SESSIONS; i++) {
		if (g_iris.sessions[i].active && !g_iris.sessions[i].closing) {
			return false;
		}
	}

	if (g_iris.pas_shutdown_required || g_iris.pas_authed) {
		g_iris.dma_shutdown_unconfirmed = true;
		if (!iris_pas_call(0x42000206ULL, 1ULL, 0, 0)) {
			iris_say("waffle VPU33 recovery deferred: PAS 9 shutdown failed; DMA retained\n");
			return false;
		}
		g_iris.pas_shutdown_required = false;
		g_iris.pas_authed = false;
		WAFFLE_IRIS_DSB();
	}

	bool powered_off = waffle_iris_return_power_off();
	if (!powered_off && g_iris.vidcc != 0) {
		uint32_t mvs0_cbcr = mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_MVS0_CBCR);
		if (mvs0_cbcr != UINT32_MAX) {
			mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_MVS0_CBCR, mvs0_cbcr & ~1u);
		}
		bool mvs0_off = iris_return_collapse(WAFFLE_VIDCC_MVS0_GDSCR);
		if (g_iris.gcc != 0) {
			(void)waffle_iris_pulse_ares(g_iris.gcc, WAFFLE_GCC_VIDEO_AXI0_CBCR, 1000u);
		}
		(void)waffle_iris_pulse_ares(g_iris.vidcc, WAFFLE_VIDCC_MVS0C_CBCR, 1000u);
		uint32_t mvs0c_cbcr = mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_MVS0C_CBCR);
		if (mvs0c_cbcr != UINT32_MAX) {
			mmio_w32(g_iris.vidcc, WAFFLE_VIDCC_MVS0C_CBCR, mvs0c_cbcr & ~1u);
		}
		bool mvs0c_off = iris_return_collapse(WAFFLE_VIDCC_MVS0C_GDSCR);
		if (g_iris.gcc != 0) {
			uint32_t axi0 = mmio_r32(g_iris.gcc, WAFFLE_GCC_VIDEO_AXI0_CBCR);
			if (axi0 != UINT32_MAX) {
				mmio_w32(g_iris.gcc, WAFFLE_GCC_VIDEO_AXI0_CBCR, axi0 & ~1u);
			}
		}
		powered_off = mvs0_off && mvs0c_off;
	}
	if (!powered_off) {
		iris_say("waffle VPU33 recovery deferred: MVS0/MVS0C collapse unconfirmed; DMA retained\n");
		return false;
	}
	g_iris.dma_shutdown_unconfirmed = false;

	if (!iris_hfi_reclaim_faulted_sessions()) {
		iris_say("waffle VPU33 recovery deferred: session DMA reclaim failed\n");
		return false;
	}

	g_iris.recovery_count++;
	g_iris.fault_recovery_pending = false;
	g_iris.hw_attempted = false;
	iris_say("waffle VPU33 fault recovery #%u complete (PAS9 off, MVS0/MVS0C collapsed, slots reclaimed)\n",
	    g_iris.recovery_count);
	return true;
}

bool
waffle_iris_hw_ensure_ready(void)
{
	uint32_t hw_enable = 1u;
	uint32_t mode = waffle_iris_boot_mode();

	iris_say("waffle ensure ready mode=%u attempted=%u ready=%u firmware=%u\n",
	    mode, (unsigned)g_iris.hw_attempted, (unsigned)g_iris.hw_ready,
	    (unsigned)g_iris.fw_present);
	if (g_iris.hw_ready) {
		return true;
	}
	if (mode < 2u) {
		iris_say("waffle full VPU bring-up gated off (waffle_iris=%u < 2)\n", mode);
		return false;
	}
	if (g_iris.hw_attempted) {
		return false;
	}
	if (PE_parse_boot_argn("iris_hw", &hw_enable, sizeof(hw_enable)) && hw_enable == 0u) {
		g_iris.hw_attempted = true;
		iris_say("waffle hardware decode disabled via boot-arg iris_hw=0\n");
		return false;
	}
	if (!waffle_iris_hw_probe_firmware()) {
		/* Leave hw_attempted false so a later OPEN_SESSION after rootfs mounts can retry. */
		return false;
	}

	g_iris.hw_attempted = true;
	iris_say("waffle power/clocks begin (%s %s)\n",
	    g_waffle_iris_platform.soc_name, g_waffle_iris_platform.vpu_rev);
	if (!waffle_iris_power_and_clocks()) {
		iris_say("waffle power/clocks failed\n");
		return false;
	}
	iris_say("waffle SMMU begin (3 device regions: QTimer/QDSS/AON)\n");
	if (!iris_smmu_setup()) {
		iris_say("waffle SMMU failed\n");
		waffle_iris_clocks_teardown_basic();
		return false;
	}
	iris_say("waffle PAS 9 begin (video_region@0x9bb00000)\n");
	if (!waffle_iris_pas_authenticate()) {
		iris_say("waffle PAS 9 failed\n");
		if (!g_iris.pas_shutdown_required) {
			waffle_iris_clocks_teardown_basic();
		}
		return false;
	}
	iris_say("waffle HFI Gen2 begin\n");
	if (!waffle_iris_boot_controller()) {
		iris_say("waffle HFI Gen2 failed\n");
		return false;
	}

	g_iris.hw_ready = true;
	iris_say("SM8650 Iris VPU v3.3 online (HFI Gen2 ready, hw_version=%#x)\n",
	    g_iris.hw_version);
	return true;
}

static void
waffle_iris_probe_stage1(void)
{
	if (!waffle_iris_map_apertures()) {
		return;
	}
	iris_say("waffle stage-1 initial GCC: ahb=%#x axi0=%#x axi1=%#x xo=%#x\n",
	    mmio_r32(g_iris.gcc, WAFFLE_GCC_VIDEO_AHB_CBCR),
	    mmio_r32(g_iris.gcc, WAFFLE_GCC_VIDEO_AXI0_CBCR),
	    mmio_r32(g_iris.gcc, WAFFLE_GCC_VIDEO_AXI1_CBCR),
	    mmio_r32(g_iris.gcc, WAFFLE_GCC_VIDEO_XO_CBCR));
	iris_say("waffle stage-1 initial VIDCC: pll0_mode=%#x mvs0c_gdscr=%#x/%#x mvs0_gdscr=%#x/%#x\n",
	    mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_PLL0_MODE),
	    mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_MVS0C_GDSCR),
	    mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_MVS0C_GDSCR + 4u),
	    mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_MVS0_GDSCR),
	    mmio_r32(g_iris.vidcc, WAFFLE_VIDCC_MVS0_GDSCR + 4u));

	bool clk_ok = waffle_iris_power_and_clocks();
	if (clk_ok) {
		iris_say("waffle stage-1 VPU33 MMIO: ver=%#x pwr_st=%#x clk_cfg=%#x pipes=%#x/%#x/%#x/%#x\n",
		    g_iris.hw_version,
		    mmio_r32(g_iris.mmio, IRIS35_CORE_POWER_STATUS),
		    mmio_r32(g_iris.mmio, IRIS35_CORE_CLOCK_CONFIG),
		    mmio_r32(g_iris.mmio, IRIS35_IDLE_PIPE + 0u),
		    mmio_r32(g_iris.mmio, IRIS35_IDLE_PIPE + 4u),
		    mmio_r32(g_iris.mmio, IRIS35_IDLE_PIPE + 8u),
		    mmio_r32(g_iris.mmio, IRIS35_IDLE_PIPE + 12u));
		waffle_iris_clocks_teardown_basic();
	}

	bool fw_ok = iris_probe_firmware_locked();
	iris_say("waffle stage-1 probe complete: clocks_mmio=%s hw_version=%#x fw_ready=%s fw_size=%u\n",
	    clk_ok ? "ok" : "fail", g_iris.hw_version, fw_ok ? "yes" : "no", g_iris.fw_size);
	g_waffle_iris_probe_done = true;
}

#ifndef ANNIBALE_IRIS_HOST_TEST
static void
waffle_iris_worker_thread(void *param __unused, wait_result_t wr __unused)
{
	uint32_t mode = waffle_iris_boot_mode();

	/* Wait politely up to 25s for ramdisk/UFS FAT16 or /private/var/firmware/ mount availability. */
	for (uint32_t i = 0; i < 50u; i++) {
		uint64_t probe_sz = 0;
		int disk = 0;
		if (annibale_image_file("fw", g_waffle_iris_platform.fw_primary, &probe_sz, &disk) != NULL ||
		    annibale_image_file("fw", g_waffle_iris_platform.fw_fallback, &probe_sz, &disk) != NULL ||
		    annibale_ufs_fat16_fw_read(g_waffle_iris_platform.fw_primary, &probe_sz, NULL, 0) ||
		    annibale_ufs_fat16_fw_read(g_waffle_iris_platform.fw_fallback, &probe_sz, NULL, 0) ||
		    (WAFFLE_IRIS_VFS_READY() && iris_probe_firmware_locked())) {
			break;
		}
		iris_sleep_us(500000u);
	}

	if (mode == 1u) {
		waffle_iris_probe_stage1();
	} else if (mode >= 2u && g_waffle_iris_lazy == 0u) {
		(void)iris_ensure_ready_locked();
		g_waffle_iris_probe_done = true;
	}
	thread_terminate(current_thread());
}
#endif

void
waffle_iris_boot_probe(void)
{
	uint32_t mode = waffle_iris_boot_mode();
	if (mode == 0u) {
		return;
	}
	if (mode >= 2u && g_waffle_iris_lazy != 0u) {
		iris_say("waffle_iris=%u lazy=1: hardware bring-up deferred to first OPEN_SESSION\n", mode);
		return;
	}
#ifdef ANNIBALE_IRIS_HOST_TEST
	if (mode == 1u) {
		waffle_iris_probe_stage1();
	} else {
		(void)iris_ensure_ready_locked();
		g_waffle_iris_probe_done = true;
	}
#else
	thread_t th;
	if (kernel_thread_start(waffle_iris_worker_thread, NULL, &th) == KERN_SUCCESS) {
		thread_set_thread_name(th, mode == 1u ? "waffle-iris-probe" : "waffle-iris-boot");
		thread_deallocate(th);
	} else {
		iris_say("warning: failed to start waffle-iris worker thread\n");
	}
#endif
}

#endif /* !ANNIBALE_IRIS_HOST_TEST || ANNIBALE_IRIS_WAFFLE_TEST */
