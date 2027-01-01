#!/usr/bin/env python3
"""Host regression tests for Phase 3 full front/rear camera & ISP optimization (waffle)."""

from pathlib import Path
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "tools" / "waffle"))
import camera_profiles as cp  # noqa: E402
from imx615_tab import HEADER as WCAM_HEADER, POWER as WCAM_POWER, REGISTER as WCAM_REG  # noqa: E402


def _fake_wcamtab(slave, reg, chip, mode, w, h, lanes, fps, ll, fl, pclk):
    pwr = WCAM_POWER.pack(3, 1, 0)
    regs = b"".join(WCAM_REG.pack(0x0100, v, 1, 0) for v in (0, 0, 1, 0))
    body = pwr + regs
    sha = hashlib.sha256(f"{chip}:{mode}".encode()).digest()
    return WCAM_HEADER.pack(
        b"WCAMTAB1", WCAM_HEADER.size + len(body), slave, reg, chip, mode,
        w, h, lanes, 43, fps, ll, fl, pclk, 1, 1, 1, 1, 1, sha,
    ) + body


class Phase3CameraSubcamTests(unittest.TestCase):
    def test_kernel_csi0_csi2_clocks_and_quiesce(self):
        inc = (REPO / "xnu/files/bsd/dev/annibale/annibale_camera_waffle.inc").read_text("utf-8")
        rear_inc = (REPO / "xnu/files/bsd/dev/annibale/annibale_camera_waffle_rear.inc").read_text("utf-8")
        # Verified camcc-pineapple.c CSI0 offsets (regression guard against off-by-4 bug)
        self.assertIn("#define WCAM_CC_CSI0PHYTIMER_CMD        0x150e0u", inc)
        self.assertIn("#define WCAM_CC_CSI0PHYTIMER_CBCR       0x150f8u", inc)
        self.assertIn("#define WCAM_CC_CSIPHY0_CBCR            0x150fcu", inc)
        self.assertIn("WCAM_CC_CSI0PHYTIMER_CMD", inc.split("wcam_rcgs[]")[1].split("};")[0])
        self.assertIn("WCAM_CC_CSI2PHYTIMER_CMD", inc.split("wcam_rcgs[]")[1].split("};")[0])
        self.assertIn("WCAM_CC_CSI0PHYTIMER_CBCR", inc.split("wcam_branches[]")[1].split("};")[0])
        self.assertIn("WCAM_CC_CSI2PHYTIMER_CBCR", inc.split("wcam_branches[]")[1].split("};")[0])
        self.assertIn("wcam_cbcr_enable(camcc, WCAM_CC_CSIPHY0_CBCR, false)", inc)
        self.assertIn("wcam_cbcr_enable(camcc, WCAM_CC_CSIPHY2_CBCR, false)", inc)
        # Multi-slot quiesce must use wcam_rear_active_slot, never hardcoded slot 0
        quiesce = inc.split("annibale_waffle_camera_return_quiesce(void)\n{")[-1]
        self.assertIn("wcam_rear_active_slot", quiesce)
        self.assertIn("wcam_rear_sensors[qslot].", quiesce)
        self.assertNotIn("wcam_rear_sensors[0].", quiesce)
        # Per-slot VCM drivers & OnePlus 12 DTSI rails (AK7316 ldom5, AK7377 ldon7, SEM1217S ldon7)
        self.assertIn("WCAM_UW_VCM_SLAVE7              0x74u", rear_inc)
        self.assertIn("WCAM_TELE_VCM_SLAVE7            0x61u", rear_inc)
        self.assertIn('"ldon7", 2800u', rear_inc)
        self.assertIn("wcam_probe_subcameras_once()", inc)
        # Phase 3 R2/R3 kernel guards: SM8650 CSIPHY v2.2.0 enhance 1.0-1.5G AFE, OV64B40 SW reset delay, RDI1 CID=1 & RDI1_DONE gate, WM1 FRAME_BASED_MODE
        self.assertIn("{0x78,0x45}", inc)
        self.assertIn("reg14 = 0x09u;", inc)
        self.assertIn("r[i].addr == 0x0103u && r[i].value == 0x01u", inc)
        self.assertIn("wait_us = 5000u;", inc)
        self.assertIn("(1u << 27) | (0u << 22) | (0x30u << 16)", inc)
        self.assertIn("bool rdi1_done = (buf_status & WCAM_RDI1_DONE) != 0u;", inc)
        self.assertIn("if (rdi1_done && !overflowed && wm1_cons == expected)", inc)
        self.assertIn("#define WCAM_WM_CFG_FRAME_BASED         (1u << 16)", inc)
        self.assertIn("#define WCAM_CSID_RDI1_FMT_MEASURE0     0x0688u", inc)
        self.assertIn("uint32_t wm1_img0 = 0x0000ffffu;", inc)
        self.assertIn("uint32_t wm1_img2 = 0x0000ffffu;", inc)
        self.assertGreaterEqual(inc.count("WCAM_WM_CFG_FRAME_BASED | 1u"), 2)

    def test_descriptor_four_sensors_and_bayer_codes(self):
        cases = [
            (1, 0x1a, 0x16, 0x9186, 21, 4096, 3072, 3, 30000, 9696, 7528, 1373620000, 16136, 24, 0, 45),
            (2, 0x10, 0x16, 0x0615, 1,  3280, 2464, 4, 30000, 3768, 2512, 286520000,  6440,  4,  0, 28),
            (3, 0x1a, 0x16, 0x0581, 1,  4000, 3000, 3, 30000, 7872, 3706, 882858000,  6440,  1,  3, 46),
            (4, 0x10, 0x300b, 0x6442, 21, 4096, 3072, 3, 30000, 1008, 3808, 720000000, 6440, 21, 2, 53),
        ]
        for sensor, slave, reg, chip, mode, w, h, lanes, fps, ll, fl, pclk, exp_sz, exp_abi, exp_bayer, exp_settle in cases:
            tab = _fake_wcamtab(slave, reg, chip, mode, w, h, lanes, fps, ll, fl, pclk)
            desc = cp.descriptor(tab, sensor)
            self.assertEqual(len(desc), exp_sz)
            fields = cp.ABI.unpack_from(desc)
            self.assertEqual(fields[0], b"RWCTAB03")
            self.assertEqual(fields[1], exp_sz)
            self.assertEqual(fields[2], sensor)
            self.assertEqual(fields[3], exp_abi)
            self.assertEqual((fields[4], fields[5]), (w, h))
            self.assertEqual(fields[7], exp_bayer)
            self.assertEqual(fields[10], exp_settle)
        with self.assertRaises(ValueError):
            cp.descriptor(_fake_wcamtab(0x1a, 0x16, 0x0581, 1, 4000, 3000, 3, 30000, 7872, 3706, 882858000), 4)

    def test_kernel_exposure_gain_math_and_pdaf_local_min_compiled(self):
        cc = os.environ.get("CC") or shutil.which("clang") or shutil.which("cc")
        self.assertIsNotNone(cc)
        c_src = r"""
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>

#define WCAM_IMX615_GAIN_UNITY 256u
#define WCAM_IMX581_GAIN_MAX   4096u
#define WCAM_OV64B40_GAIN_MAX  4095u

static uint16_t wcam_imx581_gain_reg(uint32_t gain_q8) {
    if (gain_q8 <= WCAM_IMX615_GAIN_UNITY) return 0u;
    if (gain_q8 >= WCAM_IMX581_GAIN_MAX) return 0x03c0u;
    uint32_t div = (1024u * WCAM_IMX615_GAIN_UNITY) / gain_q8;
    uint32_t reg = div >= 1024u ? 0u : (1024u - div);
    return (uint16_t)(reg > 0x03c0u ? 0x03c0u : reg);
}

static uint16_t wcam_ov64b40_gain_reg(uint32_t gain_q8) {
    if (gain_q8 <= WCAM_IMX615_GAIN_UNITY) return 0x0100u;
    if (gain_q8 >= WCAM_OV64B40_GAIN_MAX) return 0x0fffu;
    return (uint16_t)gain_q8;
}

static uint32_t pdaf_conf_from_sad(const double *sad, int n_shifts) {
    int best_idx = 0;
    double min_sad = sad[0], sum_sad = 0.0;
    for (int k = 0; k < n_shifts; k++) {
        sum_sad += sad[k];
        if (sad[k] < min_sad) { min_sad = sad[k]; best_idx = k; }
    }
    double reference = sum_sad / (double)n_shifts;
    for (int k = 0; k < n_shifts; k++) {
        if (abs(k - best_idx) <= 1 || sad[k] >= reference) continue;
        if (k > 0 && sad[k - 1] < sad[k]) continue;
        if (k + 1 < n_shifts && sad[k + 1] < sad[k]) continue;
        reference = sad[k];
    }
    if (reference <= 1e-6) return 0;
    double ratio = (reference - min_sad) / reference;
    if (ratio < 0.0) ratio = 0.0;
    uint32_t conf = (uint32_t)(ratio * 1000.0 + 0.5);
    return conf > 1000u ? 1000u : conf;
}

int main(void) {
    /* IMX581 Sony 10-bit gain curve */
    assert(wcam_imx581_gain_reg(256u) == 0u);
    assert(wcam_imx581_gain_reg(512u) == 512u);
    assert(wcam_imx581_gain_reg(1024u) == 768u);
    assert(wcam_imx581_gain_reg(4096u) == 0x03c0u);
    assert(wcam_imx581_gain_reg(16384u) == 0x03c0u);
    /* OV64B40 OmniVision linear Q8 gain curve */
    assert(wcam_ov64b40_gain_reg(128u) == 0x0100u);
    assert(wcam_ov64b40_gain_reg(256u) == 0x0100u);
    assert(wcam_ov64b40_gain_reg(1024u) == 0x0400u);
    assert(wcam_ov64b40_gain_reg(4095u) == 0x0fffu);
    assert(wcam_ov64b40_gain_reg(16384u) == 0x0fffu);
    /* PDAF local-min confidence: sharp single minimum high, periodic stripes rejected */
    double single[17];
    for (int k = 0; k < 17; k++) single[k] = 100.0 + 30.0 * fabs((double)(k - 8));
    single[8] = 10.0;
    assert(pdaf_conf_from_sad(single, 17) > 800u);
    double stripe[17];
    for (int k = 0; k < 17; k++) stripe[k] = (k % 4 == 0) ? 12.0 : 200.0;
    stripe[8] = 11.5;
    assert(pdaf_conf_from_sad(stripe, 17) < 100u);
    /* 3x optical tele scale continuity & Video-mode tele gate */
    const float ratio = 3.0f, enter_z = 2.98f, exit_z = 2.80f;
    struct { uint32_t cur; int vid; float req; uint32_t want; float exp_eff; float exp_rep; } zc[] = {
        { 1u, 0, 2.97f, 1u, 2.97f, 2.97f },
        { 1u, 0, 3.00f, 4u, 1.00f, 3.00f },
        { 4u, 0, 4.50f, 4u, 1.50f, 4.50f },
        { 4u, 0, 2.85f, 4u, 1.00f, 3.00f },
        { 4u, 0, 2.79f, 1u, 2.79f, 2.79f },
        { 1u, 1, 3.50f, 1u, 3.50f, 3.50f },
        { 4u, 1, 6.00f, 1u, 6.00f, 6.00f },
    };
    for (size_t i = 0; i < sizeof(zc) / sizeof(zc[0]); i++) {
        uint32_t want = zc[i].vid ? 1u :
            (zc[i].cur == 4u ? (zc[i].req >= exit_z ? 4u : 1u) : (zc[i].req >= enter_z ? 4u : 1u));
        assert(want == zc[i].want);
        float eff = (want == 4u) ? (zc[i].req >= ratio ? zc[i].req / ratio : 1.0f) : zc[i].req;
        float rep = (want == 4u) ? fmaxf(eff * ratio, zc[i].req) : eff;
        assert(fabsf(eff - zc[i].exp_eff) < 1e-4f);
        assert(fabsf(rep - zc[i].exp_rep) < 1e-4f);
    }
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "t.c"
            exe = Path(td) / "t"
            src.write_text(c_src, encoding="utf-8")
            subprocess.run([cc, "-Wall", "-Wextra", "-Werror", "-O2", str(src), "-lm", "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_userland_phase3_isp_p3_rtpool_and_subcam_patch(self):
        isp_video = (REPO / "tools/waffle/userland/src/camera_isp_video.inc").read_text("utf-8")
        self.assertIn("m_srgb_to_p3", isp_video)
        self.assertIn("isp->color_space == 1", isp_video)
        self.assertIn("edge_g", isp_video)
        self.assertIn("pipe_init(isp, &v->pipe, f->black);", isp_video)
        self.assertIn("isp->zoom < 1.5f", isp_video)

        rt_pool = (REPO / "tools/waffle/userland/src/camera_preview_pool.h").read_text("utf-8")
        self.assertIn("camera_preview_pool_apply", rt_pool)
        self.assertIn("camera_preview_active_pool", rt_pool)

        media_caps = (REPO / "tools/waffle/userland/src/media_video_caps.inc").read_text("utf-8")
        self.assertIn("g_annibale_video_recording_active", media_caps)
        self.assertIn("annibale_preview_sink_gate", media_caps)
        self.assertIn("ANNIBALE_PREVIEW_SINK_LAG_GATE_S", media_caps)
        self.assertIn("(now_s - pts_s) > ANNIBALE_PREVIEW_SINK_LAG_GATE_S", media_caps)
        self.assertIn("annibale_iris_prewarm_async", media_caps)
        self.assertIn("preview-sink rec=", media_caps)

        patch = (REPO / "tools/waffle/userland/phase3-camera-subcam.patch").read_text("utf-8")
        for needle in (
            "CAMERA_UW_PROFILE",
            "CAMERA_TELE_PROFILE",
            "v57_uw_specs",
            "v57_tele_specs",
            "0x0972",
            "0x0973",
            "LockAfterFocus",
            "imx581",
            "ov64b40",
            "optical rear lens handoff",
            "WAFFLE_TELE_OPTICAL_RATIO",
            "reported_zoom",
            "phys_swapped",
            "is_video_now",
            "phys_sensor >= 2u",
            "annibale_iris_prewarm_async",
            "previewStabilizationEnabled",
            "temporalNoiseReductionEnabled",
            "log_graph_nodes_brief",
            "camera_preview_pool_apply",
            'include "camera_isp_video.inc"',
            "g_annibale_video_recording_active",
            "af_window_changed_mode",
            "stream_is_video_mode_locked",
            "falling back to wide sensor 1",
        ):
            self.assertIn(needle, patch)


if __name__ == "__main__":
    unittest.main()
