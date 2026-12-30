#!/usr/bin/env python3
"""Host ASan+UBSan regression test for SM8650 Iris VPU v3.3 fault recovery."""
from __future__ import annotations

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
ANN = ROOT / "xnu" / "files" / "bsd" / "dev" / "annibale"
PUBLIC = ROOT / "xnu" / "files" / "bsd" / "sys" / "annibale_iris.h"


def extract_func(text: str, signature_regex: str) -> str:
    m = re.search(signature_regex, text, re.MULTILINE)
    if not m:
        raise AssertionError(f"Could not find function matching: {signature_regex}")
    start = m.start()
    brace = text.index("{", m.end())
    depth = 0
    for i in range(brace, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[start : i + 1]
    raise AssertionError(f"Unbalanced braces for: {signature_regex}")


HARNESS_PREFIX = r"""
#define ANNIBALE_IRIS_HOST_TEST 1
#define ANNIBALE_IRIS_WAFFLE_TEST 1
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/ioctl.h>

#ifndef __unused
#define __unused __attribute__((unused))
#endif
#ifndef __APPLE__
typedef uintptr_t user_addr_t;
#endif
typedef uintptr_t vm_offset_t;
#define DEVFS_CHAR 1
#define UID_ROOT 0
#define GID_WHEEL 0
struct proc { int pid; };
struct cdevsw {
	int (*d_open)(dev_t, int, int, struct proc *);
	int (*d_close)(dev_t, int, int, struct proc *);
	void (*d_read)(void), (*d_write)(void);
	int (*d_ioctl)(dev_t, u_long, caddr_t, int, struct proc *);
	void (*d_stop)(void), (*d_reset)(void), (*d_select)(void), (*d_mmap)(void), (*d_strategy)(void);
	int d_type;
};
static void no_operation(void) {}
#define eno_rdwrt no_operation
#define eno_stop no_operation
#define eno_reset no_operation
#define eno_select no_operation
#define eno_mmap no_operation
#define eno_strat no_operation
static int cdevsw_add(int n, const struct cdevsw *ops) { (void)n; (void)ops; return 42; }
static void *devfs_make_node(dev_t dev, int type, int uid, int gid, int mode, const char *name)
{ (void)dev; (void)type; (void)uid; (void)gid; (void)mode; (void)name; return (void *)1; }
#define PAGE_SIZE 16384u
#define WAFFLE_IRIS_DSB() do {} while (0)

#include "annibale_iris_private.h"
__PWROFF_DEFS__
#include "annibale_waffle_iris_regs.inc"

struct iris_controller g_iris;

static uint32_t gcc_regs[0x40000u / 4u];
static uint32_t vidcc_regs[0x10000u / 4u];
static uint32_t vpu_regs[0xf0000u / 4u];

static bool mock_pas_fail = false;
static bool mock_collapse_fail = false;
static bool mock_pipes_busy = false;
static bool mock_tlb_fail = false;
static bool mock_ensure_should_succeed = true;
static unsigned mock_pas_shutdown_calls = 0;
static unsigned mock_alloc_calls = 0;
static unsigned mock_free_calls = 0;
static unsigned mock_mvs0c_ares_pulses = 0;
static unsigned mock_axi0_ares_pulses = 0;
static uint32_t mock_tx_cursor = 0;
static bool mock_auto_ack = true;

bool annibale_platform_is_waffle(void) { return true; }
uint32_t waffle_iris_boot_mode(void) { return 2u; }
void waffle_iris_boot_probe(void) {}
bool waffle_iris_hw_probe_firmware(void) { return true; }
bool iris_hw_probe_firmware(void) { return true; }

static void iris_lock_acquire(void) {}
static void iris_lock_release(void) {}
static int iris_caller_pid(struct proc *p) { return p ? p->pid : 0; }

void iris_sleep_us(uint32_t us) { (void)us; }
static bool iris_smmu_return_quiesce(void) { return true; }

static int32_t adreno8_scm_call(uint64_t cmd, uint64_t arginfo, uint64_t a0,
    uint64_t a1, uint64_t a2, uint64_t a3, uint64_t *answer)
{
	(void)arginfo; (void)a1; (void)a2; (void)a3;
	if (cmd == 0x42000206ULL) {
		assert(a0 == IRIS_PAS_ID);
		mock_pas_shutdown_calls++;
		*answer = mock_pas_fail ? 5ULL : 0ULL;
		return mock_pas_fail ? -1 : 0;
	}
	*answer = 0;
	return 0;
}

static uint32_t mock_mmio_r32(vm_offset_t base, uint32_t off)
{
	if (base == (vm_offset_t)gcc_regs) return gcc_regs[off / 4u];
	if (base == (vm_offset_t)vidcc_regs) return vidcc_regs[off / 4u];
	if (base == (vm_offset_t)vpu_regs) return vpu_regs[off / 4u];
	return UINT32_MAX;
}

static void mock_mmio_w32(vm_offset_t base, uint32_t off, uint32_t v)
{
	if (base == (vm_offset_t)gcc_regs) {
		if (off == WAFFLE_GCC_VIDEO_AXI0_CBCR && (v & WAFFLE_CBCR_ARES_BIT))
			mock_axi0_ares_pulses++;
		gcc_regs[off / 4u] = v;
		return;
	}
	if (base == (vm_offset_t)vidcc_regs) {
		if (off == WAFFLE_VIDCC_MVS0C_CBCR && (v & WAFFLE_CBCR_ARES_BIT))
			mock_mvs0c_ares_pulses++;
		vidcc_regs[off / 4u] = v;
		if ((off == WAFFLE_VIDCC_MVS0_GDSCR || off == WAFFLE_VIDCC_MVS0C_GDSCR) && (v & 1u)) {
			if (!mock_collapse_fail) {
				vidcc_regs[(off + 4u) / 4u] |= (1u << 15);
				vidcc_regs[(off + 4u) / 4u] &= ~(1u << 16);
			}
		}
		return;
	}
	if (base == (vm_offset_t)vpu_regs) {
		vpu_regs[off / 4u] = v;
		if (off == 0xe0000u || off == 0xb005cu) {
			/* NoC LPI request -> ack */
			vpu_regs[(off + 4u) / 4u] |= 1u;
		} else if (off == 0xb0054u && v == 0u) {
			vpu_regs[0xb0058u / 4u] = 0u;
		}
	}
}

static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static void push_msg(const uint8_t *msg, uint32_t len)
{
	struct hfi_queue_header *q = (struct hfi_queue_header *)(g_iris.uc_region.kva + 0x120u + sizeof(*q));
	uint32_t *ring = (uint32_t *)(g_iris.uc_region.kva + IRIS_HFI_MSGQ_OFF);
	for (uint32_t i = 0; i < len / 4u; i++) {
		ring[(q->write_idx + i) % IRIS_HFI_Q_DWORDS] = get32(msg + i * 4u);
	}
	q->write_idx = (q->write_idx + len / 4u) % IRIS_HFI_Q_DWORDS;
}

static void push_reply(uint32_t sid, uint32_t type, uint32_t id, uint32_t port, uint32_t flags)
{
	uint8_t msg[64] = {0};
	put32(msg, 64); put32(msg + 4, sid); put32(msg + 28, 1);
	put32(msg + 32, 32); put32(msg + 36, type); put32(msg + 40, flags);
	put32(msg + 48, port); put32(msg + 52, id);
	push_msg(msg, sizeof(msg));
}

static void push_system_error(void)
{
	uint8_t msg[64] = {0};
	put32(msg, 64); put32(msg + 4, 0u); put32(msg + 28, 1u);
	put32(msg + 32, 32); put32(msg + 36, 0x05000003u); put32(msg + 40, 0x8u);
	push_msg(msg, sizeof(msg));
}

void iris_cache_clean_inval(const void *addr, size_t len)
{
	(void)len;
	if (!mock_auto_ack || !g_iris.uc_region.kva || addr != (const void *)(g_iris.uc_region.kva + 0x120u))
		return;
	struct hfi_queue_header *q = (struct hfi_queue_header *)addr;
	uint32_t *ring = (uint32_t *)(g_iris.uc_region.kva + IRIS_HFI_CMDQ_OFF);
	while (mock_tx_cursor != q->write_idx) {
		uint32_t bytes = ring[mock_tx_cursor];
		assert(bytes >= 32 && bytes <= 1024 && (bytes & 3u) == 0);
		uint8_t msg[1024];
		for (uint32_t i = 0; i < bytes / 4u; i++) {
			put32(msg + 4u * i, ring[(mock_tx_cursor + i) % IRIS_HFI_Q_DWORDS]);
		}
		mock_tx_cursor = (mock_tx_cursor + bytes / 4u) % IRIS_HFI_Q_DWORDS;
		uint32_t sid = get32(msg + 4);
		for (uint32_t off = 32; off < bytes; off += get32(msg + off)) {
			uint32_t type = get32(msg + off + 4);
			uint32_t port = get32(msg + off + 16);
			uint32_t id = get32(msg + off + 20);
			if (type == HFI_CMD_OPEN || type == HFI_CMD_START || type == HFI_CMD_STOP || type == HFI_CMD_CLOSE) {
				push_reply(sid, type, id, port, HFI_FW_FLAGS_SUCCESS);
			}
		}
	}
	q->read_idx = q->write_idx;
}

bool iris_dma_alloc_map(struct iris_dma_buf *buf, uint32_t iova, uint32_t size, bool cached)
{
	(void)cached;
	mock_alloc_calls++;
	uint32_t aligned = (size + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u);
	buf->kva = (vm_offset_t)calloc(1, aligned);
	assert(buf->kva != 0);
	buf->iova = iova;
	buf->size = aligned;
	return true;
}

bool iris_dma_free_unmap(struct iris_dma_buf *buf)
{
	if (!buf || !buf->kva || !buf->size) return true;
	if (mock_tlb_fail) return false;
	free((void *)buf->kva);
	memset(buf, 0, sizeof(*buf));
	mock_free_calls++;
	return true;
}

static int copyin(user_addr_t src, void *dst, size_t n) { memcpy(dst, (const void *)src, n); return 0; }
static int copyout(const void *src, user_addr_t dst, size_t n) { memcpy((void *)dst, src, n); return 0; }

static void reset_hw_regs_awake(void)
{
	memset(gcc_regs, 0, sizeof(gcc_regs));
	memset(vidcc_regs, 0, sizeof(vidcc_regs));
	memset(vpu_regs, 0, sizeof(vpu_regs));
	gcc_regs[WAFFLE_GCC_VIDEO_AXI0_CBCR / 4u] = 1u;
	vidcc_regs[WAFFLE_VIDCC_MVS0C_GDSCR / 4u] = 0u;
	vidcc_regs[(WAFFLE_VIDCC_MVS0C_GDSCR + 4u) / 4u] = (1u << 16);
	vidcc_regs[WAFFLE_VIDCC_MVS0_GDSCR / 4u] = 0u;
	vidcc_regs[(WAFFLE_VIDCC_MVS0_GDSCR + 4u) / 4u] = (1u << 16);
	vidcc_regs[WAFFLE_VIDCC_MVS0C_CBCR / 4u] = 1u;
	vidcc_regs[WAFFLE_VIDCC_MVS0_CBCR / 4u] = 1u;
	vidcc_regs[WAFFLE_VIDCC_XO_CBCR / 4u] = 1u;
	vpu_regs[0xb0080u / 4u] = 2u; /* IRIS35_CORE_POWER_STATUS */
	vpu_regs[0xb0088u / 4u] = 0u; /* IRIS35_CORE_CLOCK_CONFIG */
	for (unsigned i = 0; i < 4u; i++) {
		vpu_regs[(0x70u + 4u * i) / 4u] = mock_pipes_busy ? 0u : (1u << 22);
	}
}

bool waffle_iris_hw_ensure_ready(void)
{
	if (g_iris.hw_ready) return true;
	if (g_iris.hw_attempted) return false;
	g_iris.hw_attempted = true;
	if (!mock_ensure_should_succeed) return false;
	reset_hw_regs_awake();
	g_iris.gcc = (vm_offset_t)gcc_regs;
	g_iris.vidcc = (vm_offset_t)vidcc_regs;
	g_iris.mmio = (vm_offset_t)vpu_regs;
	g_iris.pas_authed = true;
	g_iris.pas_shutdown_required = true;
	g_iris.dma_shutdown_unconfirmed = true;
	g_iris.hw_ready = true;
	struct hfi_queue_header *qhdr = (struct hfi_queue_header *)(g_iris.uc_region.kva + 0x120u);
	memset(qhdr, 0, 3u * sizeof(*qhdr));
	mock_tx_cursor = 0;
	return true;
}

bool iris_hw_ensure_ready(void) { return waffle_iris_hw_ensure_ready(); }
"""

HARNESS_MAIN = r"""
static void reset_env(void)
{
	for (unsigned i = 0; i < IRIS_MAX_SESSIONS; i++) {
		mock_tlb_fail = false;
		iris_free_session_buffers(&g_iris.sessions[i]);
	}
	if (g_iris.uc_region.kva) free((void *)g_iris.uc_region.kva);
	if (g_iris.sfr_region.kva) free((void *)g_iris.sfr_region.kva);
	memset(&g_iris, 0, sizeof(g_iris));
	g_iris.uc_region.kva = (vm_offset_t)calloc(1, IRIS_IOVA_UC_SIZE);
	g_iris.uc_region.size = IRIS_IOVA_UC_SIZE;
	g_iris.sfr_region.kva = (vm_offset_t)calloc(1, IRIS_IOVA_SFR_SIZE);
	g_iris.sfr_region.size = IRIS_IOVA_SFR_SIZE;
	mock_pas_fail = false;
	mock_collapse_fail = false;
	mock_pipes_busy = false;
	mock_tlb_fail = false;
	mock_ensure_should_succeed = true;
	mock_pas_shutdown_calls = 0;
	mock_alloc_calls = 0;
	mock_free_calls = 0;
	mock_mvs0c_ares_pulses = 0;
	mock_axi0_ares_pulses = 0;
	mock_tx_cursor = 0;
	assert(waffle_iris_hw_ensure_ready());
}

static struct iris_encoder_params make_enc_params(void)
{
	struct iris_encoder_params ep;
	memset(&ep, 0, sizeof(ep));
	ep.session.codec_type = IRIS_CODEC_H264;
	ep.session.width = 640;
	ep.session.height = 480;
	ep.bitrate = 4000000;
	ep.fps = 30;
	ep.key_interval = 60;
	return ep;
}

static int trigger_fault_on_encode(uint32_t sid, struct proc *p)
{
	uint8_t y[640 * 480];
	uint8_t uv[640 * 240];
	uint8_t out[128];
	memset(y, 16, sizeof(y));
	memset(uv, 128, sizeof(uv));
	push_system_error();
	struct iris_encode_frame ef = { sid, 0, (uintptr_t)y, (uintptr_t)uv, 640, 640, (uintptr_t)out, sizeof(out), 0 };
	return iris_dev_ioctl(0, IRIS_IOC_ENCODE_FRAME, (caddr_t)&ef, 0, p);
}

static void case_system_error_recovers_after_close(void)
{
	reset_env();
	struct proc p = { .pid = 42 };
	struct iris_encoder_params ep = make_enc_params();
	assert(iris_dev_ioctl(0, IRIS_IOC_OPEN_ENCODER, (caddr_t)&ep, 0, &p) == 0);
	assert(ep.session.session_id == 1);

	assert(trigger_fault_on_encode(ep.session.session_id, &p) == EIO);
	assert(!g_iris.hw_ready && g_iris.fault_recovery_pending);
	assert(mock_free_calls == 0); /* ZERO DMA freed while session is still open */
	assert(g_iris.sessions[0].active);

	uint32_t sid = ep.session.session_id;
	(void)iris_dev_ioctl(0, IRIS_IOC_CLOSE_SESSION, (caddr_t)&sid, 0, &p);
	assert(mock_pas_shutdown_calls == 1);
	assert(mock_free_calls > 0);
	assert(!g_iris.sessions[0].active);
	assert(!g_iris.fault_recovery_pending);
	assert(!g_iris.hw_attempted);
	assert(!g_iris.dma_shutdown_unconfirmed);
	assert(g_iris.recovery_count == 1);

	/* Re-opening succeeds cleanly in slot 1! */
	ep = make_enc_params();
	assert(iris_dev_ioctl(0, IRIS_IOC_OPEN_ENCODER, (caddr_t)&ep, 0, &p) == 0);
	assert(ep.session.session_id == 1);
	sid = ep.session.session_id;
	assert(iris_dev_ioctl(0, IRIS_IOC_CLOSE_SESSION, (caddr_t)&sid, 0, &p) == 0);
	puts("PASS: system-error-recovers-after-close");
}

static void case_pas_shutdown_fail_retains_dma(void)
{
	reset_env();
	struct proc p = { .pid = 42 };
	struct iris_encoder_params ep = make_enc_params();
	assert(iris_dev_ioctl(0, IRIS_IOC_OPEN_ENCODER, (caddr_t)&ep, 0, &p) == 0);
	mock_pas_fail = true;
	assert(trigger_fault_on_encode(ep.session.session_id, &p) == EIO);
	uint32_t sid = ep.session.session_id;
	assert(iris_dev_ioctl(0, IRIS_IOC_CLOSE_SESSION, (caddr_t)&sid, 0, &p) == EIO);
	assert(mock_pas_shutdown_calls == 1);
	assert(mock_free_calls == 0);
	assert(g_iris.dma_shutdown_unconfirmed);
	assert(g_iris.sessions[0].active);
	assert(g_iris.hw_attempted);
	puts("PASS: pas-shutdown-fail-retains-dma");
}

static void case_gdsc_collapse_fail_retains_dma(void)
{
	reset_env();
	struct proc p = { .pid = 42 };
	struct iris_encoder_params ep = make_enc_params();
	assert(iris_dev_ioctl(0, IRIS_IOC_OPEN_ENCODER, (caddr_t)&ep, 0, &p) == 0);
	mock_collapse_fail = true;
	assert(trigger_fault_on_encode(ep.session.session_id, &p) == EIO);
	uint32_t sid = ep.session.session_id;
	assert(iris_dev_ioctl(0, IRIS_IOC_CLOSE_SESSION, (caddr_t)&sid, 0, &p) == EIO);
	assert(mock_pas_shutdown_calls == 1);
	assert(mock_free_calls == 0);
	assert(g_iris.dma_shutdown_unconfirmed);
	assert(g_iris.sessions[0].active);
	assert(g_iris.hw_attempted);
	puts("PASS: gdsc-collapse-fail-retains-dma");
}

static void case_forced_collapse_when_pipes_busy(void)
{
	reset_env();
	struct proc p = { .pid = 42 };
	struct iris_encoder_params ep = make_enc_params();
	assert(iris_dev_ioctl(0, IRIS_IOC_OPEN_ENCODER, (caddr_t)&ep, 0, &p) == 0);
	mock_pipes_busy = true;
	reset_hw_regs_awake();
	assert(trigger_fault_on_encode(ep.session.session_id, &p) == EIO);
	uint32_t sid = ep.session.session_id;
	(void)iris_dev_ioctl(0, IRIS_IOC_CLOSE_SESSION, (caddr_t)&sid, 0, &p);
	assert(mock_pas_shutdown_calls == 1);
	assert(mock_axi0_ares_pulses >= 1 && mock_mvs0c_ares_pulses >= 1);
	assert(mock_free_calls > 0);
	assert(!g_iris.sessions[0].active);
	assert(!g_iris.hw_attempted);
	assert(!g_iris.dma_shutdown_unconfirmed);
	puts("PASS: forced-collapse-when-pipes-busy");
}

static void case_recovery_budget_cap(void)
{
	reset_env();
	struct proc p = { .pid = 42 };
	for (unsigned r = 0; r < IRIS_MAX_RECOVERIES; r++) {
		struct iris_encoder_params ep = make_enc_params();
		assert(iris_dev_ioctl(0, IRIS_IOC_OPEN_ENCODER, (caddr_t)&ep, 0, &p) == 0);
		assert(trigger_fault_on_encode(ep.session.session_id, &p) == EIO);
		uint32_t sid = ep.session.session_id;
		(void)iris_dev_ioctl(0, IRIS_IOC_CLOSE_SESSION, (caddr_t)&sid, 0, &p);
		assert(!g_iris.sessions[0].active);
		assert(!g_iris.hw_attempted);
		assert(g_iris.recovery_count == r + 1u);
	}
	/* 5th fault exhausts IRIS_MAX_RECOVERIES and retains safely. */
	struct iris_encoder_params ep = make_enc_params();
	assert(iris_dev_ioctl(0, IRIS_IOC_OPEN_ENCODER, (caddr_t)&ep, 0, &p) == 0);
	unsigned frees_before = mock_free_calls;
	assert(trigger_fault_on_encode(ep.session.session_id, &p) == EIO);
	uint32_t sid = ep.session.session_id;
	(void)iris_dev_ioctl(0, IRIS_IOC_CLOSE_SESSION, (caddr_t)&sid, 0, &p);
	assert(mock_free_calls == frees_before);
	assert(g_iris.sessions[0].active);
	assert(g_iris.hw_attempted);
	assert(g_iris.recovery_count == IRIS_MAX_RECOVERIES);
	puts("PASS: recovery-budget-cap");
}

static void case_post_fault_return_poweroff(void)
{
	reset_env();
	g_iris.hw_ready = false;
	g_iris.fault_recovery_pending = true;
	g_iris.pas_authed = true;
	g_iris.pas_shutdown_required = true;
	g_iris.dma_shutdown_unconfirmed = true;
	assert(annibale_iris_return_quiesce());
	assert(mock_pas_shutdown_calls == 1);
	assert(!g_iris.pas_authed && !g_iris.pas_shutdown_required);
	assert(!g_iris.dma_shutdown_unconfirmed);
	puts("PASS: post-fault-return-poweroff");
}

int main(void)
{
	case_system_error_recovers_after_close();
	case_pas_shutdown_fail_retains_dma();
	case_gdsc_collapse_fail_retains_dma();
	case_forced_collapse_when_pipes_busy();
	case_recovery_budget_cap();
	case_post_fault_return_poweroff();
	if (g_iris.uc_region.kva) free((void *)g_iris.uc_region.kva);
	if (g_iris.sfr_region.kva) free((void *)g_iris.sfr_region.kva);
	puts("ALL 6 WAFFLE IRIS RECOVERY CASES PASSED");
	return 0;
}
"""


def main() -> int:
    hfi_src = (ANN / "annibale_iris_hfi.c").read_text()
    hfi_src = re.sub(r'__asm__ volatile\("dsb (?:ld|sy)" ::: "memory"\);', "(void)0;", hfi_src)
    hfi_src = re.sub(r"^static inline uint32_t\nmmio_r32\(.*?\n\}\n", "", hfi_src, flags=re.MULTILINE | re.DOTALL)
    hfi_src = re.sub(r"^static inline void\nmmio_w32\(.*?\n\}\n", "", hfi_src, flags=re.MULTILINE | re.DOTALL)
    hfi_src = hfi_src.replace("mmio_r32", "mock_mmio_r32").replace("mmio_w32", "mock_mmio_w32")
    sess_src = (ANN / "annibale_iris.c").read_text()
    pwroff_src = (ANN / "annibale_iris_poweroff.inc").read_text()
    hw_src = (ANN / "annibale_iris_hw.c").read_text()
    waffle_src = (ANN / "annibale_waffle_iris.inc").read_text()

    defs = "\n".join(line for line in pwroff_src.splitlines() if line.startswith("#define "))
    funcs = "\n\n".join([
        extract_func(pwroff_src, r"^static bool\niris_return_poll\("),
        extract_func(pwroff_src, r"^static bool\niris_return_noc\("),
        extract_func(pwroff_src, r"^static bool\niris_return_collapse\("),
        extract_func(hw_src, r"^static bool\niris_pas_call\("),
        extract_func(waffle_src, r"^static bool\nwaffle_iris_pulse_ares\("),
        extract_func(waffle_src, r"^bool\nwaffle_iris_return_power_off\("),
        extract_func(waffle_src, r"^bool\nwaffle_iris_hw_recover\("),
        extract_func(hw_src, r"^bool\nannibale_iris_return_quiesce\("),
    ])
    funcs = funcs.replace("mmio_r32", "mock_mmio_r32").replace("mmio_w32", "mock_mmio_w32")
    # Remove unused iris_return_power_off call in annibale_iris_return_quiesce (we are waffle)
    funcs = funcs.replace(": iris_return_power_off()", ": false")

    with tempfile.TemporaryDirectory(prefix="waffle-iris-recovery-") as td:
        d = Path(td)
        (d / "sys").mkdir()
        (d / "sys" / "annibale_iris.h").write_text(PUBLIC.read_text())
        (d / "sys" / "ioccom.h").write_text(
            "#ifdef __APPLE__\n#include_next <sys/ioccom.h>\n#else\n#include <sys/ioctl.h>\n#endif\n"
        )
        for name in ("annibale_iris_private.h", "annibale_iris_buffers.inc",
                     "annibale_iris_encode.inc", "annibale_waffle_iris_regs.inc"):
            (d / name).write_text((ANN / name).read_text())
        prefix = HARNESS_PREFIX.replace("__PWROFF_DEFS__", defs)
        source = "\n\n".join([prefix, hfi_src, sess_src, funcs, HARNESS_MAIN])
        c_file = d / "test.c"
        exe = d / "test"
        c_file.write_text(source)
        cmd = [
            "clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-unused-variable",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            f"-I{d}", str(c_file), "-o", str(exe),
        ]
        subprocess.run(cmd, check=True)
        env = dict(os.environ)
        env["ASAN_OPTIONS"] = "detect_leaks=0"
        run = subprocess.run([str(exe)], capture_output=True, text=True, env=env)
        sys.stdout.write(run.stdout)
        sys.stderr.write(run.stderr)
        return run.returncode


if __name__ == "__main__":
    raise SystemExit(main())
