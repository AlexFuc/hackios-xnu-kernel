#!/usr/bin/env python3
"""Host tests for the OnePlus 12 (waffle) fingerprint hardware profile.

The constants in xnu/files/bsd/sys/annibale_fp_waffle.h were read from a live
PJD110 unit (ColorOS 16, BP2A.250605.015) through
/sys/firmware/devicetree/base/soc/fingerprint_dev and the stock
oplus_bsp_uff_fp_driver sysfs, plus /sys/class/regulator/regulator.38.
They are pinned here so a later kernel transport cannot drift from the
device facts.
"""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PROFILE_H = ROOT / "xnu/files/bsd/sys/annibale_fp_waffle.h"

HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "annibale_fp_waffle.h"

int main(void)
{
	assert(strcmp(ANNIBALE_FP_WAFFLE_COMPATIBLE, "oplus,fp_spi") == 0);
	assert(strcmp(ANNIBALE_FP_WAFFLE_MODULE, "oplus_bsp_uff_fp_driver") == 0);
	assert(strcmp(ANNIBALE_FP_WAFFLE_DEVNODE, "/dev/fingerprint_dev") == 0);
	assert(ANNIBALE_FP_WAFFLE_IOCTL_MAGIC == 'O');

	/* TLMM f000000.pinctrl owns GPIO 89 (reset) and GPIO 92 (IRQ). */
	assert(ANNIBALE_FP_WAFFLE_TLMM_PHYS == 0x0f100000UL);
	assert(ANNIBALE_FP_WAFFLE_GPIO_RESET == 89u);
	assert(ANNIBALE_FP_WAFFLE_GPIO_IRQ == 92u);
	assert(strcmp(ANNIBALE_FP_WAFFLE_IRQ_NAME, "oplusfp") == 0);

	/* LDOB14 (regulator.38 pm_humu_l14) fixed at 3.008 V. */
	assert(strcmp(ANNIBALE_FP_WAFFLE_LDO_NAME, "ldob14") == 0);
	assert(ANNIBALE_FP_WAFFLE_LDO_UV == 3008000u);
	assert(ANNIBALE_FP_WAFFLE_LDO_MIN_UV == 3008000u);
	assert(ANNIBALE_FP_WAFFLE_LDO_MAX_UV == 3008000u);
	assert(ANNIBALE_FP_WAFFLE_LDO_HEADROOM_UV == 150000u);
	assert(ANNIBALE_FP_WAFFLE_POWER_DELAY_MS == 0u);
	assert(ANNIBALE_FP_WAFFLE_NOTIFY_TPINFO == 1u);

	/* Goodix G7s optical UFF sensor properties. */
	assert(strcmp(ANNIBALE_FP_WAFFLE_SENSOR_ID, "G_OPTICAL_G7s_uff") == 0);
	assert(strcmp(ANNIBALE_FP_WAFFLE_SENSOR_TYPE, "optical") == 0);
	assert(strcmp(ANNIBALE_FP_WAFFLE_SENSOR_LOC, "720::2353") == 0);
	assert(strcmp(ANNIBALE_FP_WAFFLE_SENSOR_ROT, "77.5") == 0);
	return 0;
}
"""


def test_header_compiles_and_matches_capture():
    cc = None
    for cand in ("/usr/bin/clang", "/usr/bin/cc"):
        if Path(cand).exists():
            cc = cand
            break
    assert cc, "no host C compiler"
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "harness.c"
        exe = Path(td) / "harness"
        src.write_text(HARNESS)
        subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-I", str(PROFILE_H.parent), str(src), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


def test_profile_notes_tee_spi():
    s = PROFILE_H.read_text()
    # The profile must keep the finding that SPI is TEE-mediated, so nobody
    # assumes a plain QUP spi_device exists on this board.
    assert "TEE \"spi TA\"" in s
    assert "no fingerprint child under any QUP SPI controller" in s
    assert "annibale_fp_waffle.h" in s


def main():
    test_header_compiles_and_matches_capture()
    test_profile_notes_tee_spi()
    print("annibale fp waffle hardware profile tests: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
