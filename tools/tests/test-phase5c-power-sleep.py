#!/usr/bin/env python3
"""Host ASan+UBSan regression suite for Phase 5C (SM8650 power/sleep, charge limit, BT/QBG/SSC backoff, modem quiesce)."""
from pathlib import Path
import os
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
ANNIBALE = ROOT / "xnu/files/bsd/dev/annibale"
BOOT_DEFAULTS = ROOT / "xnu/files/pexpert/gen/waffle_boot_defaults.h"
BATTERY_C = ANNIBALE / "annibale_battery.c"
QBG_INC = ANNIBALE / "annibale_waffle_qbg.inc"
EPSS_PROTO_H = ANNIBALE / "annibale_epss_proto.h"
CPUFREQ_C = ANNIBALE / "annibale_cpufreq.c"
BT_IOS_C = ANNIBALE / "annibale_bt_ios.c"
BT_UART_C = ANNIBALE / "annibale_bt_uart.c"
MODEM_OPS = ANNIBALE / "annibale_waffle_modem_ops.inc"
SENSORS_C = ANNIBALE / "annibale_sensors.c"
SENSORS_SSC = ANNIBALE / "annibale_sensors_ssc.inc"
PERF_BENCH = ROOT / "tools/waffle/userland/src/waffle_perf_bench.inc"


def extract_fn(text: str, signature: str) -> str:
    idx = text.index(signature)
    brace = text.index("{", idx)
    depth = 0
    for pos in range(brace, len(text)):
        ch = text[pos]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return text[idx : pos + 1]
    raise RuntimeError(f"unterminated function: {signature}")


def check_static_contracts() -> None:
    defaults = BOOT_DEFAULTS.read_text(encoding="utf-8")
    for token in (
        "wifi_lpi=3",
        "fb_panel_sleep=1",
        "touch_sleep=1",
        "ufs_native_auto_hibern8=2",
        "psci_idle=1",
        "waffle_battmgr=1",
        "waffle_epss_events=1",
    ):
        assert token in defaults, f"missing Phase 5C default token {token} in waffle_boot_defaults.h"
    # Never enable SM8750-only deep whole-chip sleep (psci_idle=3) or native USB default on waffle
    assert "psci_idle=3" not in defaults, "psci_idle=3 is SM8750-only and forbidden in waffle defaults"
    assert "usb_gadget=" not in defaults and "usbmuxd=" not in defaults

    bt_ios = BT_IOS_C.read_text(encoding="utf-8")
    bt_uart = BT_UART_C.read_text(encoding="utf-8")
    assert "annibale_bt_uart_irq_attached()" in bt_ios and "annibale_display_is_off()" in bt_ios
    assert "bool\nannibale_bt_uart_irq_attached(void)" in bt_uart

    qbg = QBG_INC.read_text(encoding="utf-8")
    assert "QBG_DARK_PERIOD_S" in qbg
    assert "annibale_waffle_battery_power_sample(&bm_state)" in qbg
    assert "annibale_display_power_event()" in qbg
    # Iron rule: never write TZ XPU-locked SPMI PPID 0x726 directly
    assert "QBG_SPMI_OPC_EXT_WRITEL" in qbg and "spmi_write(" not in qbg

    sensors_c = SENSORS_C.read_text(encoding="utf-8")
    sensors_ssc = SENSORS_SSC.read_text(encoding="utf-8")
    assert "sensors_ssc_sleep" in sensors_c
    assert "annibale_display_power_event()" in sensors_c
    assert "#define SNS_CLIENT_MSGID_DISABLE" in sensors_ssc
    assert "SSC_RESTS" in sensors_ssc
    assert "(1u << SSC_PROX)" not in sensors_ssc[sensors_ssc.index("#define SSC_RESTS"):sensors_ssc.index("static uint16_t ssc_cfg_txn")]

    modem_ops = MODEM_OPS.read_text(encoding="utf-8")
    fn = extract_fn(modem_ops, "static bool\nwaffle_pas_shutdown_active(")
    assert "if (allow_sleep)" in fn
    assert "ok = ok && (g_waffle_modem.dsm_assigned_mask == 0u);" in fn

    bench = PERF_BENCH.read_text(encoding="utf-8")
    assert "cmd_perf_soak(" in bench
    assert "kern.annibale.sensors_ssc_sleep" in bench
    assert "kern.annibale.waffle_charge_limit" in bench
    assert "kern.annibale.battery_power_capture" in bench


def run_compiled_unit_tests() -> None:
    batt_text = BATTERY_C.read_text(encoding="utf-8")
    epss_text = EPSS_PROTO_H.read_text(encoding="utf-8")
    cpufreq_text = CPUFREQ_C.read_text(encoding="utf-8")
    modem_text = MODEM_OPS.read_text(encoding="utf-8")

    compute_limits_fn = extract_fn(batt_text, "static void\nwaffle_battmgr_compute_limits(")
    epss_touch_fn = extract_fn(epss_text, "static inline bool\nepss_touch_active(")
    perf_touch_fn = extract_fn(cpufreq_text, "static bool\nperf_touch_active(")
    pas_shutdown_fn = extract_fn(modem_text, "static bool\nwaffle_pas_shutdown_active(")

    c_src = f"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define os_atomic_load(p, order) (*(p))
static uint64_t touch_at;

{compute_limits_fn}
{epss_touch_fn}
{perf_touch_fn}

/* Minimal mock environment to test real waffle_pas_shutdown_active() preemption safety. */
#define WAFFLE_MPSS_FW_PAS_ID  4u
#define WAFFLE_MPSS_DTB_PAS_ID 38u
#define MPSS_SMEM_HWLOCK_OWNER 0x1u
static bool mpss_pas_fw_authed, mpss_pas_dtb_authed;
static struct {{ uint32_t dsm_assigned_mask; bool shutdown_done; }} g_waffle_modem;
static uint32_t mock_tcsr_lock;
static uintptr_t tcsr_lock_base = (uintptr_t)&mock_tcsr_lock;
static unsigned g_unassign_dsm_calls, g_unassign_shared_calls, g_sleep_calls, g_aoss_off_calls;
static bool g_unassign_dsm_succeeds = true;

static bool modem_pas_claim(void) {{ return true; }}
static void modem_pas_finish(bool terminal) {{ (void)terminal; }}
static void smp2p_mpss_set_stop(void) {{}}
static void modem_sleep_ms(uint32_t ms) {{ (void)ms; g_sleep_calls++; }}
static int64_t annibale_tz_pas_shutdown(uint32_t pas, uint64_t *res1, bool *terminal) {{
    (void)pas; *res1 = 0; *terminal = true; return 0;
}}
static bool annibale_aoss_send_msg(const char *msg) {{ (void)msg; g_aoss_off_calls++; return true; }}
static bool mpss_drop_proxy_votes(void) {{ return true; }}
static void mmio_wr(uintptr_t addr, uint32_t v) {{ *(volatile uint32_t *)addr = v; }}
static void waffle_modem_unassign_dsm_to_hlos(void) {{
    g_unassign_dsm_calls++;
    if (g_unassign_dsm_succeeds) g_waffle_modem.dsm_assigned_mask = 0u;
}}
static void waffle_modem_unassign_shared_to_hlos(void) {{ g_unassign_shared_calls++; }}
static void waffle_modem_sync_sysctl(void) {{}}

{pas_shutdown_fn}

static void test_charge_limits(void) {{
    uint32_t icl = 0, ichg = 0;
    bool en = false;

    /* 1. Default disabled (limit=0): 95% SoC at 34 C charges normally on USB host (raw_usb_type=1) */
    waffle_battmgr_compute_limits(1, 3400, 4200000, 9500, 0, true, &icl, &ichg, &en);
    assert(en && icl == 900000u && ichg == 1200000u);

    /* 2. Limit 100 behaves as disabled */
    waffle_battmgr_compute_limits(2, 3400, 4200000, 9900, 100, true, &icl, &ichg, &en);
    assert(en && icl == 1500000u && ichg == 1500000u);

    /* 3. Opt-in 80% limit: charges at 79.99%, cuts at 80.00% keeping 500 mA USB system power */
    waffle_battmgr_compute_limits(2, 3400, 4200000, 7999, 80, true, &icl, &ichg, &en);
    assert(en && icl == 1500000u && ichg == 1500000u);
    waffle_battmgr_compute_limits(2, 3400, 4200000, 8000, 80, true, &icl, &ichg, &en);
    assert(!en && icl == 500000u && ichg == 0u);

    /* 4. 3% hysteresis band: stays paused at 78.00% and 77.01%, resumes at 77.00% */
    waffle_battmgr_compute_limits(2, 3400, 4200000, 7800, 80, false, &icl, &ichg, &en);
    assert(!en && icl == 500000u && ichg == 0u);
    waffle_battmgr_compute_limits(2, 3400, 4200000, 7701, 80, false, &icl, &ichg, &en);
    assert(!en && icl == 500000u && ichg == 0u);
    waffle_battmgr_compute_limits(2, 3400, 4200000, 7700, 80, false, &icl, &ichg, &en);
    assert(en && icl == 1500000u && ichg == 1500000u);

    /* 5. Warm derate (41..44.9 C) still applies when below charge limit */
    waffle_battmgr_compute_limits(2, 4200, 4200000, 6000, 80, true, &icl, &ichg, &en);
    assert(en && icl == 900000u && ichg == 800000u);

    /* 6. Thermal / over-voltage cutoff ALWAYS overrides charge limit & stays cut in hysteresis band */
    waffle_battmgr_compute_limits(2, 4500, 4200000, 5000, 80, true, &icl, &ichg, &en);
    assert(!en && icl == 500000u && ichg == 0u);
    waffle_battmgr_compute_limits(2, 4300, 4200000, 5000, 80, false, &icl, &ichg, &en);
    assert(!en && icl == 500000u && ichg == 0u);
    waffle_battmgr_compute_limits(2, 4200, 4460000, 5000, 80, true, &icl, &ichg, &en);
    assert(!en && icl == 500000u && ichg == 0u);
    waffle_battmgr_compute_limits(2, 4200, 4390000, 5000, 80, false, &icl, &ichg, &en);
    assert(en && icl == 900000u && ichg == 800000u);
}}

static void test_touch_timestamps(void) {{
    /* Concurrent newer touch timestamp (touched > now) must stay active without unsigned wraparound */
    assert(!epss_touch_active(1000, 0, 300));
    assert(epss_touch_active(1000, 1005, 300));
    assert(epss_touch_active(1000, 800, 300));
    assert(!epss_touch_active(1000, 700, 300));

    touch_at = 0;
    assert(!perf_touch_active(1000, 300));
    touch_at = 1005;
    assert(perf_touch_active(1000, 300));
    touch_at = 800;
    assert(perf_touch_active(1000, 300));
    touch_at = 700;
    assert(!perf_touch_active(1000, 300));
}}

static void test_modem_late_quiesce(void) {{
    /* Case A: Graceful thread-context stop releases PAS + DSM + shared cleanly */
    mpss_pas_fw_authed = mpss_pas_dtb_authed = true;
    g_waffle_modem.dsm_assigned_mask = 0x7u;
    g_waffle_modem.shutdown_done = false;
    g_unassign_dsm_calls = g_unassign_shared_calls = g_sleep_calls = g_aoss_off_calls = 0;
    g_unassign_dsm_succeeds = true;
    assert(waffle_pas_shutdown_active(true, true));
    assert(g_waffle_modem.dsm_assigned_mask == 0u && g_waffle_modem.shutdown_done);
    assert(g_unassign_dsm_calls == 1u && g_unassign_shared_calls == 1u && g_aoss_off_calls == 1u);

    /* Case B: Late non-sleeping quiesce AFTER graceful stop succeeds with zero sleeping calls */
    g_unassign_dsm_calls = g_unassign_shared_calls = g_sleep_calls = 0;
    assert(waffle_pas_shutdown_active(false, false));
    assert(g_unassign_dsm_calls == 0u && g_unassign_shared_calls == 0u && g_sleep_calls == 0u);

    /* Case C: Late non-sleeping quiesce with DSM STILL assigned (abnormal panic) must NOT sleep
     * or call waffle_modem_unassign_dsm_to_hlos(), and must return false so return-gate knows DSM is held. */
    mpss_pas_fw_authed = mpss_pas_dtb_authed = true;
    g_waffle_modem.dsm_assigned_mask = 0x7u;
    g_waffle_modem.shutdown_done = false;
    g_unassign_dsm_calls = g_unassign_shared_calls = g_sleep_calls = 0;
    assert(!waffle_pas_shutdown_active(false, false));
    assert(g_waffle_modem.dsm_assigned_mask == 0x7u);
    assert(g_unassign_dsm_calls == 0u && g_unassign_shared_calls == 0u && g_sleep_calls == 0u);
}}

int main(void) {{
    test_charge_limits();
    test_touch_timestamps();
    test_modem_late_quiesce();
    printf("PASS: Phase 5C charge-limit hysteresis, touch wraparound, and modem late-quiesce (ASan+UBSan)\\n");
    return 0;
}}
"""
    with tempfile.TemporaryDirectory(prefix="phase5c-power-") as td:
        src = Path(td) / "phase5c.c"
        exe = Path(td) / "phase5c"
        src.write_text(c_src, encoding="utf-8")
        subprocess.run(
            [
                os.environ.get("CC", "clang"),
                "-std=c11",
                "-O1",
                "-g",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fsanitize=address,undefined",
                "-fno-omit-frame-pointer",
                str(src),
                "-o",
                str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)


def main() -> None:
    check_static_contracts()
    run_compiled_unit_tests()


if __name__ == "__main__":
    main()
