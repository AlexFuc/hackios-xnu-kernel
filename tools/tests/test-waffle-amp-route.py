#!/usr/bin/env python3
"""Host test for OnePlus 12 (waffle) TFA9874 earpiece/speaker route switching.

Compiles the real annibale_audio_amp.c + annibale_waffle_amp.inc against a
simulated dual-TFA9874 register file (0x34 top earpiece, 0x35 bottom speaker)
under ASan+UBSan and verifies:
  - Speaker route powers on both 0x34 (+2 dB) and 0x35 (+5 dB)
  - Live switch to Receiver powers down 0x35 (PWDN=1, AMPE=0) and runs 0x34 solo
  - Live switch back to Speaker restarts both 0x34 and 0x35
  - Idle route switch updates target without touching I2C, next power(true) applies it
  - Failed live route switch latches amp_route_repower and recovers on retry
  - Invalid route value fails closed
"""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DEV = ROOT / "xnu/files/bsd/dev/annibale"
SYS = ROOT / "xnu/files/bsd/sys"

HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

/* Minimal kernel stubs for compiling annibale_audio_amp.c + annibale_waffle_amp.inc on host */
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
typedef void *lck_grp_t;
typedef void *lck_mtx_t;
#define LCK_GRP_ATTR_NULL NULL
#define LCK_ATTR_NULL NULL
#define NSEC_PER_USEC 1000u
#define NSEC_PER_MSEC 1000000u
#define ANNIBALE_RPMH_MODE_HPM 7u
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#define __builtin_arm_dsb(x) do { (void)(x); } while (0)

static lck_grp_t *lck_grp_alloc_init(const char *n, void *a) { (void)n; (void)a; static int g; return (lck_grp_t *)&g; }
static lck_mtx_t *lck_mtx_alloc_init(lck_grp_t *g, void *a) { (void)g; (void)a; static int m[4]; static int idx; return (lck_mtx_t *)&m[idx++ & 3]; }
static void lck_mtx_lock(lck_mtx_t *m) { (void)m; }
static void lck_mtx_unlock(lck_mtx_t *m) { (void)m; }
static void delay_for_interval(uint32_t v, uint32_t s) { (void)v; (void)s; }
static bool PE_parse_boot_argn(const char *name, void *val, int len) { (void)name; (void)val; (void)len; return false; }
static bool annibale_platform_is_waffle(void) { return true; }
static bool annibale_rpmh_regulator(const char *n, uint32_t mv, bool on, uint32_t m) { (void)n; (void)mv; (void)on; (void)m; return true; }
static void annibale_guard_pcm_volume(void) {}

static uint32_t fake_tlmm[0x200000 / 4];
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size) {
    (void)phys; (void)size;
    /* Make SDA (GPIO78) and SCL (GPIO79) read high (free bus) */
    fake_tlmm[(0x1000u * 78u + 4u) / 4u] = 1u;
    fake_tlmm[(0x1000u * 79u + 4u) / 4u] = 1u;
    return (vm_offset_t)fake_tlmm;
}

/* Intercept annibale_i2c_xfer inside annibale_audio_amp.c with a simulated dual TFA9874 register model */
struct fake_t74 {
    uint16_t regs[256];
    bool fail_next_write;
};
static struct fake_t74 chip[2];
static bool fail_addr34_start;
static unsigned i2c_xfers;

static struct fake_t74 *chip_for(uint8_t addr) {
    if (addr == 0x34u) return &chip[0];
    if (addr == 0x35u) return &chip[1];
    return NULL;
}

static void reset_chips(void) {
    memset(chip, 0, sizeof(chip));
    for (int i = 0; i < 2; i++) {
        chip[i].regs[0x03] = 0x0c74u; /* TFA9874 rev */
        chip[i].regs[0x00] = 0x0001u; /* PWDN=1 */
        chip[i].regs[0x02] = 0x22c8u;
    }
    fail_addr34_start = false;
    i2c_xfers = 0;
}

static void update_chip_fsm(struct fake_t74 *c) {
    uint16_t pwdn = c->regs[0x00] & 1u;
    uint16_t ampe = (c->regs[0x00] >> 3) & 1u;
    if (pwdn) {
        c->regs[0x11] &= ~(1u << 7);        /* CLKS = 0 */
        c->regs[0x14] = (uint16_t)(c->regs[0x14] & ~(0xfu << 3)); /* MANSTATE = 0 */
    } else {
        c->regs[0x11] |= (1u << 7);         /* CLKS = 1 */
        uint16_t st = ampe ? 9u : 6u;
        c->regs[0x14] = (uint16_t)((c->regs[0x14] & ~(0xfu << 3)) | (st << 3));
    }
}

static bool fake_i2c_xfer(uint8_t addr, const uint8_t *wbuf, size_t wlen, uint8_t *rbuf, size_t rlen) {
    i2c_xfers++;
    struct fake_t74 *c = chip_for(addr);
    if (!c) return false;
    if (wlen == 0 && rlen == 0) return true; /* scan probe */
    if (wlen == 3 && rlen == 0) {
        uint8_t reg = wbuf[0];
        uint16_t val = (uint16_t)(((uint16_t)wbuf[1] << 8) | wbuf[2]);
        if (addr == 0x34u && fail_addr34_start && reg == 0x00u &&
            (c->regs[0x00] & 1u) == 1u && (val & 1u) == 0u) {
            return false;
        }
        if (reg == 0x00u && (val & 2u)) {
            /* I2CR auto-clears */
            c->regs[0x00] = 0x0001u;
        } else {
            c->regs[reg] = val;
        }
        update_chip_fsm(c);
        return true;
    }
    if (wlen == 1 && rlen == 2) {
        uint16_t val = c->regs[wbuf[0]];
        rbuf[0] = (uint8_t)(val >> 8);
        rbuf[1] = (uint8_t)(val & 0xffu);
        return true;
    }
    return false;
}

#define KERNEL 1
#define annibale_i2c_xfer real_annibale_i2c_xfer_unused
/* Include real audio header & driver, redirecting I2C calls to fake_i2c_xfer */
#include "annibale_audio.h"
#undef annibale_i2c_xfer
static bool real_i2c_bridge(uint8_t a, const uint8_t *w, size_t wl, uint8_t *r, size_t rl) {
    return fake_i2c_xfer(a, w, wl, r, rl);
}
#define annibale_i2c_xfer(...) real_i2c_bridge(__VA_ARGS__)

/* Filter out kernel header #includes when embedding annibale_audio_amp.c */
AMP_SOURCE

static uint16_t chip_pwdn(int ch) { return chip[ch].regs[0x00] & 1u; }
static uint16_t chip_ampe(int ch) { return (chip[ch].regs[0x00] >> 3) & 1u; }
static uint16_t chip_gain(int ch) { return (chip[ch].regs[0x61] >> 6) & 0xfu; }

int main(void) {
    reset_chips();
    assert(annibale_audio_amp_probe());
    assert(power_state == AMP_POWER_OFF);
    assert(chip_pwdn(0) == 1u && chip_pwdn(1) == 1u);

    /* 1. Default SPEAKER route powers on BOTH 0x34 (+2 dB, 13) and 0x35 (+5 dB, 10) */
    assert(annibale_audio_amp_power(true));
    assert(power_state == AMP_POWER_ON);
    assert(chip_pwdn(0) == 0u && chip_ampe(0) == 1u && chip_gain(0) == 13u);
    assert(chip_pwdn(1) == 0u && chip_ampe(1) == 1u && chip_gain(1) == 10u);

    /* 2. Live switch to RECEIVER powers down 0x35 (PWDN=1, AMPE=0) and runs 0x34 solo (+2 dB) */
    assert(annibale_audio_amp_set_route(ANNIBALE_AUDIO_ROUTE_RECEIVER));
    assert(power_state == AMP_POWER_ON && amp_route == ANNIBALE_AUDIO_ROUTE_RECEIVER);
    assert(chip_pwdn(0) == 0u && chip_ampe(0) == 1u && chip_gain(0) == 13u);
    assert(chip_pwdn(1) == 1u && chip_ampe(1) == 0u);

    /* 3. Live switch back to SPEAKER restores BOTH 0x34 and 0x35 */
    assert(annibale_audio_amp_set_route(ANNIBALE_AUDIO_ROUTE_SPEAKER));
    assert(power_state == AMP_POWER_ON && amp_route == ANNIBALE_AUDIO_ROUTE_SPEAKER);
    assert(chip_pwdn(0) == 0u && chip_ampe(0) == 1u && chip_gain(0) == 13u);
    assert(chip_pwdn(1) == 0u && chip_ampe(1) == 1u && chip_gain(1) == 10u);

    /* 4. Live route failure sets amp_route_repower; retrying same route recovers */
    fail_addr34_start = true;
    assert(!annibale_audio_amp_set_route(ANNIBALE_AUDIO_ROUTE_RECEIVER));
    assert(amp_route == ANNIBALE_AUDIO_ROUTE_RECEIVER && amp_route_repower == true);
    assert(power_state == AMP_POWER_OFF);
    fail_addr34_start = false;
    assert(annibale_audio_amp_set_route(ANNIBALE_AUDIO_ROUTE_RECEIVER));
    assert(amp_route_repower == false && power_state == AMP_POWER_ON);
    assert(chip_pwdn(0) == 0u && chip_ampe(0) == 1u);
    assert(chip_pwdn(1) == 1u && chip_ampe(1) == 0u);

    /* 5. Power off -> idle switch to SPEAKER does zero I2C -> next power(true) starts both */
    assert(annibale_audio_amp_power(false));
    assert(power_state == AMP_POWER_OFF && chip_pwdn(0) == 1u && chip_pwdn(1) == 1u);
    unsigned x0 = i2c_xfers;
    assert(annibale_audio_amp_set_route(ANNIBALE_AUDIO_ROUTE_SPEAKER));
    assert(i2c_xfers == x0 && power_state == AMP_POWER_OFF);
    assert(annibale_audio_amp_power(true));
    assert(chip_pwdn(0) == 0u && chip_ampe(0) == 1u && chip_pwdn(1) == 0u && chip_ampe(1) == 1u);

    /* 6. Invalid route fails closed */
    assert(!annibale_audio_amp_set_route(2u));
    assert(amp_route == ANNIBALE_AUDIO_ROUTE_SPEAKER);

    puts("Waffle TFA9874 earpiece/speaker route host test: PASS");
    return 0;
}
'''

amp_src = (DEV / "annibale_audio_amp.c").read_text(encoding="utf-8")
# Strip kernel-only #includes and rename the bit-bang annibale_i2c_xfer definition
filtered = []
for line in amp_src.splitlines():
    if line.startswith("#include <") or line.startswith("extern vm_offset_t ml_io_map"):
        continue
    if line == "bool annibale_i2c_xfer(uint8_t addr, const uint8_t *wbuf, size_t wlen, uint8_t *rbuf, size_t rlen);":
        continue
    filtered.append(line)
amp_text = "\n".join(filtered)
# Rename the bit-bang function definition so it doesn't collide with our macro,
# and mock gpio_in() high so simulated pull-ups keep SDA/SCL free across tlmm_wr(GPIO_IO, 0).
amp_text = amp_text.replace(
    "bool\nannibale_i2c_xfer(uint8_t addr,",
    "static bool __attribute__((unused))\nbitbang_annibale_i2c_xfer_unused(uint8_t addr,",
)
amp_text = amp_text.replace(
    "return (tlmm_rd(GPIO_IO(pin)) & 1u) != 0;",
    "(void)pin; return true;",
)

with tempfile.TemporaryDirectory() as d:
    p = Path(d)
    src = p / "test_amp_route.c"
    src.write_text(HARNESS.replace("AMP_SOURCE", amp_text), encoding="utf-8")
    exe = p / "test_amp_route"
    cc = os.environ.get("CC", "clang")
    subprocess.run([
        cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-function", "-Wno-unused-parameter",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        "-I", str(DEV), "-I", str(SYS),
        str(src), "-o", str(exe),
    ], check=True)
    subprocess.run([str(exe)], check=True)
