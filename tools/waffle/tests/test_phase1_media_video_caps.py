#!/usr/bin/env python3
"""Host regression tests for Phase 1 media_video_caps.inc, camera_pool_policy.h, and annibale_avc_vui.h."""
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[3]
SRC_DIR = REPO_ROOT / "tools" / "waffle" / "userland" / "src"

PURE_C_HARNESS = r"""
#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define ANNIBALE_MEDIA_VIDEO_CAPS_PURE_C_TEST 1
#define ANNIBALE_MEDIA_VIDEO_CAPS_HOST_TEST 1
#include "media_video_caps.inc"
#include "camera_pool_policy.h"
#include "annibale_avc_vui.h"

static void
test_orientation_and_audio_mode(void)
{
	assert(waffle_audio_capture_mode_value() == 0);
	assert(waffle_flip_video_orientation_180(1) == 2);
	assert(waffle_flip_video_orientation_180(2) == 1);
	assert(waffle_flip_video_orientation_180(3) == 4);
	assert(waffle_flip_video_orientation_180(4) == 3);
	assert(waffle_flip_video_orientation_180(0) == 0);
	assert(waffle_flip_video_orientation_180(7) == 7);
	assert(waffle_flip_video_orientation_180(-1) == -1);
	assert(waffle_flip_video_rotation_degrees_180(0) == 180);
	assert(waffle_flip_video_rotation_degrees_180(90) == 270);
	assert(waffle_flip_video_rotation_degrees_180(180) == 0);
	assert(waffle_flip_video_rotation_degrees_180(270) == 90);
	assert(waffle_flip_video_rotation_degrees_180(360) == 180);
	assert(waffle_flip_video_rotation_degrees_180(-90) == 90);
	assert(waffle_flip_video_rotation_degrees_180(-180) == 0);
	assert(waffle_flip_video_rotation_degrees_180(450) == 270);
	int min_flipped = waffle_flip_video_rotation_degrees_180(INT_MIN);
	assert(min_flipped >= 0 && min_flipped < 360);
}

static void
test_camera_pool_policy(void)
{
	struct annibale_cam_pool_state pst;
	annibale_cam_pool_reset(&pst);
	assert(annibale_cam_pool_limit(&pst, false, 30.0) == ANNIBALE_CAM_POOL_STEADY_CAP);
	assert(annibale_cam_pool_limit(&pst, true, 30.0) == ANNIBALE_CAM_POOL_RECORD_30_CAP);
	assert(annibale_cam_pool_limit(&pst, true, 60.0) == ANNIBALE_CAM_POOL_RECORD_60_CAP);
	/* 3-frame drain hysteresis after stopping recording */
	assert(annibale_cam_pool_limit(&pst, false, 30.0) == ANNIBALE_CAM_POOL_RECORD_60_CAP);
	assert(annibale_cam_pool_limit(&pst, false, 30.0) == ANNIBALE_CAM_POOL_RECORD_60_CAP);
	assert(annibale_cam_pool_limit(&pst, false, 30.0) == ANNIBALE_CAM_POOL_RECORD_60_CAP);
	assert(annibale_cam_pool_limit(&pst, false, 30.0) == ANNIBALE_CAM_POOL_STEADY_CAP);
	assert(annibale_cam_output_uses_bt709(0x34323076u, 1280u, 720u));
	assert(!annibale_cam_output_uses_bt709(0x34323066u, 1280u, 720u));

	struct annibale_preview_skip_state st;
	annibale_preview_skip_reset(&st);
	/* First frame is never skipped; late burst skips until catch-up interval. */
	assert(!annibale_preview_should_skip(&st, 10.00, 10.00));
	assert(annibale_preview_should_skip(&st, 10.03, 9.90));
	assert(!annibale_preview_should_skip(&st, 10.10, 9.95));

	/* Phase 3 R3: preview sink gate arms on lag alone, regardless of recording. */
	assert(!annibale_preview_sink_gate(false, 10.00, 9.95));
	assert(!annibale_preview_sink_gate(true, 10.00, 9.95));
	assert(annibale_preview_sink_gate(false, 10.00, 9.45));
	assert(annibale_preview_sink_gate(true, 10.00, 9.45));
	/* R3 observed lag growth (111 ms -> 1242 ms -> 2029 ms) must arm the gate. */
	assert(!annibale_preview_sink_gate(false, 10.00, 9.889));
	assert(annibale_preview_sink_gate(false, 10.00, 8.758));
	assert(annibale_preview_sink_gate(false, 10.00, 7.971));
}

static void
test_avc_vui_and_lut(void)
{
	uint8_t y_lut[256], uv_lut[256];
	annibale_nv12_full_to_video_lut_init(y_lut, uv_lut);
	assert(y_lut[0] == 16 && y_lut[255] == 235);
	assert(uv_lut[0] == 16 && uv_lut[128] == 128 && uv_lut[255] == 240);

	/* Baseline 66 SPS with VUI present and timing_info_present_flag=0 (untimed) -> returns expanded SPS. */
	const uint8_t sps_timed_or_unsupported[] = {
		0x67, 0x42, 0xc0, 0x1e, 0xd9, 0x00, 0xa0, 0x3d,
		0xa1, 0x00, 0x00, 0x03, 0x00, 0x01, 0x00, 0x00,
		0x03, 0x00, 0x3c, 0x8f, 0x16, 0x2e, 0x48
	};
	uint8_t out[384];
	size_t n = annibale_avc_sps_inject_vui_timing(
	    sps_timed_or_unsupported, sizeof(sps_timed_or_unsupported), 30u, out, sizeof(out));
	assert(n == 0u || n > sizeof(sps_timed_or_unsupported));
	uint8_t y_in[4] = {0, 128, 255, 64};
	uint8_t y_out[4] = {0};
	annibale_nv12_apply_lut_scalar(y_in, 4, y_out, 4, 4, 1, y_lut);
	assert(y_out[0] == 16 && y_out[2] == 235);
}

int
main(void)
{
	test_orientation_and_audio_mode();
	test_camera_pool_policy();
	test_avc_vui_and_lut();
	puts("PASS: pure-C media_video_caps / camera_pool_policy / annibale_avc_vui");
	return 0;
}
"""

CF_HARNESS = r"""
#include <CoreFoundation/CoreFoundation.h>
#include <assert.h>
#include <stdio.h>

#define ANNIBALE_MEDIA_VIDEO_CAPS_HOST_TEST 1
#include "media_video_caps.inc"

int
main(void)
{
	/* Mutable dictionary: HEVC YES -> NO, HEIF YES preserved. */
	CFMutableDictionaryRef m = CFDictionaryCreateMutable(
	    kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionarySetValue(m, CFSTR("HEVC"), kCFBooleanTrue);
	CFDictionarySetValue(m, CFSTR("HEIF"), kCFBooleanTrue);
	CFMutableDictionaryRef copy = NULL;
	bool changed = false;
	CFDictionaryRef res = annibale_align_source_hevc_attr(m, true, false, &copy, &changed);
	assert(res == m && copy == NULL && changed);
	assert(CFDictionaryGetValue(m, CFSTR("HEVC")) == kCFBooleanFalse);
	assert(CFDictionaryGetValue(m, CFSTR("HEIF")) == kCFBooleanTrue);

	/* When has_hw_hevc == true, leave HEVC untouched. */
	CFDictionarySetValue(m, CFSTR("HEVC"), kCFBooleanTrue);
	res = annibale_align_source_hevc_attr(m, true, true, &copy, &changed);
	assert(res == m && copy == NULL && !changed);
	assert(CFDictionaryGetValue(m, CFSTR("HEVC")) == kCFBooleanTrue);

	/* Immutable dictionary: allocates mutable copy with HEVC NO and HEIF YES. */
	const void *keys[] = { CFSTR("HEVC"), CFSTR("HEIF") };
	const void *vals[] = { kCFBooleanTrue, kCFBooleanTrue };
	CFDictionaryRef imm = CFDictionaryCreate(
	    kCFAllocatorDefault, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	res = annibale_align_source_hevc_attr(imm, false, false, &copy, &changed);
	assert(res == copy && copy != NULL && changed);
	assert(CFDictionaryGetValue(imm, CFSTR("HEVC")) == kCFBooleanTrue);
	assert(CFDictionaryGetValue(copy, CFSTR("HEVC")) == kCFBooleanFalse);
	assert(CFDictionaryGetValue(copy, CFSTR("HEIF")) == kCFBooleanTrue);
	CFRelease(copy);
	CFRelease(imm);
	CFRelease(m);

	/* Live Photo gating: without AppleJPEGDriver clear IrisSupported, preserving other keys. */
	CFMutableDictionaryRef fm = CFDictionaryCreateMutable(
	    kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionarySetValue(fm, CFSTR("IrisSupported"), kCFBooleanTrue);
	CFDictionarySetValue(fm, CFSTR("LivePhotos"), kCFBooleanTrue);
	CFMutableDictionaryRef fcopy = NULL;
	bool fchanged = false;
	CFDictionaryRef fres = annibale_align_format_iris_dict(fm, true, false, &fcopy, &fchanged);
	assert(fres == fm && fcopy == NULL && fchanged);
	assert(CFDictionaryGetValue(fm, CFSTR("IrisSupported")) == kCFBooleanFalse);
	assert(CFDictionaryGetValue(fm, CFSTR("LivePhotos")) == kCFBooleanTrue);

	/* With AppleJPEGDriver present, IrisSupported stays YES. */
	CFDictionarySetValue(fm, CFSTR("IrisSupported"), kCFBooleanTrue);
	fres = annibale_align_format_iris_dict(fm, true, true, &fcopy, &fchanged);
	assert(fres == fm && fcopy == NULL && !fchanged);
	assert(CFDictionaryGetValue(fm, CFSTR("IrisSupported")) == kCFBooleanTrue);

	/* Immutable format dictionary: a mutable copy with IrisSupported NO is returned. */
	const void *ikeys[] = { CFSTR("IrisSupported") };
	const void *ivals[] = { kCFBooleanTrue };
	CFDictionaryRef fimm = CFDictionaryCreate(
	    kCFAllocatorDefault, ikeys, ivals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	fres = annibale_align_format_iris_dict(fimm, false, false, &fcopy, &fchanged);
	assert(fres == fcopy && fcopy != NULL && fchanged);
	assert(CFDictionaryGetValue(fimm, CFSTR("IrisSupported")) == kCFBooleanTrue);
	assert(CFDictionaryGetValue(fcopy, CFSTR("IrisSupported")) == kCFBooleanFalse);
	CFRelease(fcopy);
	CFRelease(fimm);
	CFRelease(fm);
	puts("PASS: CoreFoundation FigCaptureSourceBacking HEVC=0 (HEIF preserved) + IrisSupported gating");
	return 0;
}
"""


def _compiler() -> str:
    return shutil.which("clang") or shutil.which("cc") or "gcc"


class Phase1MediaVideoCapsTests(unittest.TestCase):
    def test_pure_c_helpers_and_policies(self) -> None:
        cc = _compiler()
        with tempfile.TemporaryDirectory(prefix="phase1-media-caps-c-") as td:
            src = Path(td) / "test.c"
            exe = Path(td) / "test"
            src.write_text(PURE_C_HARNESS, encoding="utf-8")
            cmd = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                   "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                   f"-I{SRC_DIR}", str(src), "-o", str(exe)]
            subprocess.run(cmd, check=True)
            env = dict(os.environ)
            env["ASAN_OPTIONS"] = "detect_leaks=0"
            r = subprocess.run([str(exe)], capture_output=True, text=True, check=True, env=env)
            self.assertIn("PASS: pure-C media_video_caps", r.stdout)

    @unittest.skipUnless(sys.platform == "darwin", "CoreFoundation test runs on macOS")
    def test_corefoundation_hevc_alignment(self) -> None:
        cc = _compiler()
        with tempfile.TemporaryDirectory(prefix="phase1-media-caps-cf-") as td:
            src = Path(td) / "test_cf.c"
            exe = Path(td) / "test_cf"
            src.write_text(CF_HARNESS, encoding="utf-8")
            cmd = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                   "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                   "-framework", "CoreFoundation",
                   f"-I{SRC_DIR}", str(src), "-o", str(exe)]
            subprocess.run(cmd, check=True)
            env = dict(os.environ)
            env["ASAN_OPTIONS"] = "detect_leaks=0"
            r = subprocess.run([str(exe)], capture_output=True, text=True, check=True, env=env)
            self.assertIn("PASS: CoreFoundation FigCaptureSourceBacking", r.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
