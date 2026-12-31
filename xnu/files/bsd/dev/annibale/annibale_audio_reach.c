/*
 * ADSP AudioReach driver for REDMI K90 (annibale):
 * Implements the AudioReach APM playback & shared-memory transport on SM8750 LPASS:
 *   - Apps SMMU (0x15000000) stream 0x1001, 0x1081, 0x1061 bypass mapping
 *   - 64 KiB contiguous shared DMA buffer at [0xcf66f000, 0xcf67f000) in lowdma
 *     with DSP address = buffer_pa | (1ULL << 32)
 *   - Subgraph SG_SPEAKER (0x4005): MOD_I2S_SINK (0x0700100a) on secondary MI2S (GPIO121-124)
 *   - Subgraph SG_PLAY (0x4001): MOD_WR_SHMEM (0x07001000) -> MOD_PCM_DEC (0x07001005) ->
 *     MOD_PCM_CNV (0x07001003) -> MOD_I2S_SINK
 *   - Speaker protection via annibale_guard (200 Hz HPF + RMS/fast/slow thermal & excursion limiter)
 */

#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/kernel.h>
#include <sys/param.h>
#include <sys/annibale_audio.h>
#include <sys/systm.h>
#include <sys/uio.h>
#if defined(KERNEL)
#include <sys/sysctl.h>
#endif
#include "annibale_apps_smmu_private.h"

extern kern_return_t thread_terminate(thread_t thread);
#if defined(KERNEL)
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter,
    integer_t priority, thread_t *new_thread);
#endif
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);

typedef bool (*annibale_gpr_event_fn)(uint32_t src_port, uint32_t dst_port, uint32_t opcode,
    uint32_t token, const void *payload, uint32_t len);

extern void annibale_adsp_init(void);
extern bool annibale_adsp_gpr_ready(void);
extern bool annibale_adsp_gpr_send(const void *pkt, uint32_t len, uint32_t wait_ms,
    uint32_t *rsp_opcode, uint32_t *rsp_words, uint32_t max_words);
extern void annibale_adsp_set_gpr_event(annibale_gpr_event_fn handler);
extern bool annibale_audio_amp_probe(void);
extern bool annibale_audio_amp_power(bool on);
extern void annibale_audio_amp_set_volume(uint32_t below_eighths_db, bool muted);
extern void annibale_audio_amp_status(const char *when);
#if defined(KERNEL)
extern bool annibale_platform_is_waffle(void);
extern bool annibale_adsp_is_hw_up(void);
extern bool annibale_mic_is_active(void);
#endif

#define say(...) printf("daudio: " __VA_ARGS__)

/* Apps SMMU definitions */
#define APPS_SMMU_PHYS          0x15000000UL
#define APPS_SMMU_SIZE          0x00100000UL
#define SMMU_IDR0               0x020u
#define SMMU_IDR1               0x024u
#define SMMU_SMR(n)             (0x800u + 4u * (n))
#define SMMU_S2CR(n)            (0xc00u + 4u * (n))
#define SMMU_CBAR(n)            (0x1000u + 4u * (n))
#define SMMU_CBA2R(n)           (0x1800u + 4u * (n))
#define SMMU_SMR_VALID          (1u << 31)
#define AUDIO_STREAM            0x1001u
#define AUDIO_STREAM_ALT1       0x1081u
#define AUDIO_STREAM_ALT2       0x1061u

#define TLMM_PHYS               0x0f100000UL
#define TLMM_SIZE               0x00150000UL

/* Preferred lowdma physical window [0xcf66f000, 0xcf67f000) */
#define LOWDMA_AUDIO_PA         0xcf66f000ULL

/* AudioReach APM Definitions */
#define GPR_DOMAIN_ADSP         2u
#define GPR_DOMAIN_APPS         3u
#define OUR_PORT                0x2001u
#define APM_IID                 1u
#define AMDB_IID                3u
#define APM_CMD_GET_SPF_STATE   0x01001021u
#define APM_CMD_RSP_GET_SPF_STATE 0x02001007u
#define AMDB_CMD_REGISTER_MODULES 0x01001031u
#define GPR_BASIC_RSP_RESULT    0x02001005u
#define AR_ENOTEXIST            19u
#define APM_SPF_STATE_NOT_READY 0u
#define APM_SPF_STATE_READY     1u
#define OP_GRAPH_OPEN           0x01001000u
#define OP_GRAPH_PREPARE        0x01001001u
#define OP_GRAPH_START          0x01001002u
#define OP_GRAPH_STOP           0x01001003u
#define OP_GRAPH_CLOSE          0x01001004u
#define OP_GRAPH_FLUSH          0x01001005u
#define OP_SET_CFG              0x01001006u
#define OP_MEM_MAP              0x0100100cu
#define OP_MEM_MAP_DONE         0x02001001u
#define OP_WRITE                0x0400100au
#define OP_WRITE_DONE           0x05001004u

/* Modules and Subgraphs */
#define MOD_WR_SHMEM            0x07001000u
#define MOD_PCM_CNV             0x07001003u
#define MOD_PCM_DEC             0x07001005u
#define MOD_I2S_SINK            0x0700100au
#define MOD_NXP_SPKR_PROT       0x1700b911u
#define MOD_NXP_SPKR_PROT_TX    0x1700b912u

#define SG_PLAY                 0x4001u
#define SG_SPEAKER              0x4005u

#define IID_PLAY_SHMEM          0x6001u
#define IID_PLAY_DEC            0x6002u
#define IID_PLAY_CNV            0x6003u
#define IID_PLAY_NXP            0x6004u
#define IID_SPEAKER_I2S         0x6051u

#if defined(KERNEL)
#include "annibale_waffle_nxp_cal.inc"
#endif

bool annibale_audio_reach_send_cmd(const void *raw_pkt, uint32_t raw_len, const char *descr,
    uint32_t *rsp_opcode, uint32_t *rsp_words, uint32_t max_words);
bool annibale_audio_reach_send_cfg_blob(uint32_t dst_port, const void *cfg_body, uint32_t cfg_len,
    const char *descr);
bool annibale_audio_reach_dma_info(volatile uint8_t **va_out, uint64_t *pa_out,
    uint64_t *dsp_addr_out, uint32_t *map_handle_out);
bool annibale_audio_reach_is_active(void);
void annibale_audio_reach_wake(void);
void annibale_audio_reach_init(void);

#define RATE                    48000u
#define CHANNELS                2u
#define PERIOD_FRAMES           960u            /* 20 ms @ 48 kHz */
#define PERIOD_BYTES            (PERIOD_FRAMES * CHANNELS * 2u) /* 3840 bytes */
#define SLOTS                   8u              /* 0x0000 .. 0x7800 (30 KiB) */
#define MIC_OFFSET              0x8000u         /* 0x8000 .. 0xbfff (16 KiB for capture) */
#define CMD_OFFSET              0xc000u         /* 0xc000 .. 0xffff (16 KiB for OOB GPR) */
#define BUFFER_BYTES            0x10000u        /* 64 KiB total */
#define IN_FLIGHT               5u              /* kept full while the amplifiers are on: the DSP never runs dry */
#define RING_FRAMES             32768u          /* 32768 frames (~0.68 s) */
#define RING_MASK               (RING_FRAMES - 1u)
#define PRIME_FRAMES            2880u           /* 60 ms (IN_FLIGHT periods) in the ring before a stream starts */
#define WAFFLE_PRIME_FRAMES     1920u           /* 40 ms on waffle: cut software-volume-to-ear latency cleanly */
#define WAFFLE_VOICE_PRIME_FRAMES PERIOD_FRAMES /* 20 ms on waffle during full-duplex voice/PlayAndRecord */
#define WAFFLE_DUPLEX_WARMUP_SLOTS 5u           /* 100 ms silence warmup when mic capture is active (preserves GLINK intents) */
#define WAFFLE_INLINE_SUBMIT_RETRIES 5u         /* inline 2 ms retries on transient full-duplex GLINK intent shortage */
#define WAFFLE_MAX_SUBMIT_RETRIES 5u            /* outer loop retries before stopping if ADSP remains up */
#define FADE_IN_FRAMES          96u             /* 2 ms */
#define RESTART_MS              80u
#define FADE_OUT_FRAMES         240u            /* 5 ms */
#define QUIET_PERIODS           (120u * RATE / PERIOD_FRAMES) /* 120 s silence threshold to avoid frequent amp power cycles */
#define STALL_TIMEOUT_MS        500u            /* recover SG_PLAY/SG_SPEAKER if OP_WRITE_DONE stalls */
#define MAX_STALL_RECOVERIES    4u

static vm_offset_t smmu_vbase;
static uint64_t buffer_pa;
static uint64_t dsp_address;
static volatile uint8_t *reach_buffer;
static uint32_t map_handle;
static uint32_t gpr_token = 100;

static volatile uint32_t reach_sent_count;
static volatile uint32_t reach_done_count;
static volatile uint32_t in_flight_mask;
static volatile bool reach_write_failed;
static volatile bool reach_stream_active;
static volatile bool reach_streaming;
static volatile uint32_t reach_vol_wake_gen;
static volatile bool reach_recovering;
#if defined(KERNEL)
extern void annibale_adsp_poll_rx(void);
#endif
static volatile bool reach_sound_wake;          /* a non-zero PCM frame arrived: keep/power the amplifiers */
#if defined(KERNEL)
static volatile uint32_t reach_recovery_count;
static volatile bool reach_graphs_up;
static volatile bool reach_amp_powered_stat;
static uint32_t reach_extra_db = 3u;            /* extra digital attenuation under iOS volume (boot-arg reach_extra_db=) */
#endif
static uint32_t reach_sync_mode;

static int16_t *ring_storage;
static uint32_t ring_head;
static uint32_t ring_tail;
static lck_grp_t *audio_lock_grp;
static lck_spin_t *audio_spin_lock;
static lck_mtx_t *cmd_oob_lock;

static inline uint32_t
smmu_rd(vm_offset_t off)
{
	return *(volatile uint32_t *)(smmu_vbase + off);
}

static inline void
smmu_wr(vm_offset_t off, uint32_t val)
{
	*(volatile uint32_t *)(smmu_vbase + off) = val;
	__builtin_arm_dsb(0xf);
}

/* SMMU stage-1 bypass configuration for LPASS audio stream IDs */
static bool
smmu_configure_bypass_route(uint16_t stream)
{
	uint32_t idr0 = smmu_rd(SMMU_IDR0);
	uint32_t idr1 = smmu_rd(SMMU_IDR1);
	uint32_t count = MIN(idr0 & 0xffu, 128u);
	uint32_t banks = idr1 & 0xffu;
	uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
	uint32_t bank = banks > 0 ? banks - 1u : 0u;
	uint32_t pg_size = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
	uint32_t cb = (pages + bank) * pg_size;
	uint32_t slot = ~0u;
	bool already_matched = false;

	for (uint32_t i = 0; i < count; i++) {
		uint32_t smr = smmu_rd(SMMU_SMR(i));
		uint32_t s2cr = smmu_rd(SMMU_S2CR(i));
		uint32_t mask = (smr >> 16) & 0x7fffu;

		if (!(smr & SMMU_SMR_VALID)) {
			if (slot == ~0u) {
				slot = i;
			}
			continue;
		}
		if (((smr ^ stream) & 0xffffu & ~mask) == 0) {
			if (((s2cr >> 16) & 3u) == 0 && (s2cr & 0xffu) == bank) {
				already_matched = true;
				slot = i;
				break;
			}
			return true;
		}
	}
	if (slot == ~0u) {
		say("no free SMMU stream match slot for stream %#x\n", stream);
		return false;
	}
	smmu_wr(cb, 0);                 /* SCTLR = 0 */
	smmu_wr(SMMU_CBA2R(bank), 1);   /* VA64 = 1 */
	smmu_wr(SMMU_CBAR(bank), 0x10000u);

	if (!already_matched) {
		smmu_wr(SMMU_S2CR(slot), bank);
		smmu_wr(SMMU_SMR(slot), SMMU_SMR_VALID | stream);
	}
	say("stream %#x configured for SMMU bypass: slot %u, context bank %u\n", stream, slot, bank);
	return true;
}

static bool
smmu_configure_bypass(uint16_t stream)
{
	if (smmu_vbase == 0) {
		smmu_vbase = ml_io_map(APPS_SMMU_PHYS, APPS_SMMU_SIZE);
		if (smmu_vbase == 0) {
			say("failed to map apps SMMU\n");
			return false;
		}
	}
	annibale_apps_smmu_lock();
	bool configured = smmu_configure_bypass_route(stream);
	annibale_apps_smmu_unlock();
	return configured;
}

/* ---- GPR packet builder & command dispatcher ------------------------------------------------- */

struct gpr_pkt {
	uint8_t  inline_buf[1024];
	uint8_t *buf;
	uint32_t cap;
	uint32_t len;
	bool     overflow;
};

static void
gpr_put_bytes(struct gpr_pkt *p, const void *data, uint32_t n)
{
	if (n == 0) {
		return;
	}
	if (p->buf == NULL || p->len > p->cap || n > p->cap - p->len) {
		p->overflow = true;
		return;
	}
	memcpy(p->buf + p->len, data, n);
	p->len += n;
}

static void
gpr_put32(struct gpr_pkt *p, uint32_t val)
{
	gpr_put_bytes(p, &val, 4u);
}

static void
gpr_put16(struct gpr_pkt *p, uint16_t val)
{
	gpr_put_bytes(p, &val, 2u);
}

static void
gpr_put8(struct gpr_pkt *p, uint8_t val)
{
	gpr_put_bytes(p, &val, 1u);
}

static void
gpr_set32(struct gpr_pkt *p, uint32_t offset, uint32_t val)
{
	if (p->buf == NULL || offset > p->cap || 4u > p->cap - offset) {
		p->overflow = true;
		return;
	}
	memcpy(p->buf + offset, &val, 4u);
}

static void
gpr_pad_to(struct gpr_pkt *p, uint32_t target)
{
	if (target > p->cap) {
		p->overflow = true;
		return;
	}
	while (p->len < target) {
		p->buf[p->len++] = 0;
	}
}

static void
gpr_begin_buf(struct gpr_pkt *p, uint8_t *buf, uint32_t cap, uint32_t src, uint32_t dst, uint32_t opcode)
{
	uint32_t tok = __atomic_add_fetch(&gpr_token, 1u, __ATOMIC_RELAXED);
	p->buf = buf;
	p->cap = cap;
	p->len = 0;
	p->overflow = false;
	gpr_put32(p, 0);
	gpr_put32(p, GPR_DOMAIN_ADSP | (GPR_DOMAIN_APPS << 8));
	gpr_put32(p, src);
	gpr_put32(p, dst);
	gpr_put32(p, tok);
	gpr_put32(p, opcode);
}

static void
gpr_begin(struct gpr_pkt *p, uint32_t src, uint32_t dst, uint32_t opcode)
{
	gpr_begin_buf(p, p->inline_buf, (uint32_t)sizeof(p->inline_buf), src, dst, opcode);
}

static uint32_t
gpr_finish(struct gpr_pkt *p)
{
	gpr_set32(p, 0, (6u << 4) | (p->len << 8));
	return p->len;
}

static uint32_t
gpr_cmd_begin(struct gpr_pkt *p)
{
	uint32_t at = p->len;
	gpr_put32(p, 0);
	gpr_put32(p, 0);
	gpr_put32(p, 0);
	gpr_put32(p, 0);
	return at;
}

static void
gpr_cmd_end(struct gpr_pkt *p, uint32_t at)
{
	gpr_set32(p, at + 12, p->len - at - 16);
}

static uint32_t
gpr_param_begin(struct gpr_pkt *p, uint32_t iid, uint32_t id)
{
	uint32_t at = p->len;
	gpr_put32(p, iid);
	gpr_put32(p, id);
	gpr_put32(p, 0);
	gpr_put32(p, 0);
	return at;
}

static void
gpr_param_end(struct gpr_pkt *p, uint32_t at)
{
	uint32_t payload_size = p->len >= at + 16u ? p->len - at - 16u : 0u;
	gpr_set32(p, at + 8, payload_size);
	gpr_pad_to(p, at + ((p->len - at + 7u) & ~7u));
}

struct reach_module {
	uint32_t module;
	uint32_t iid;
	uint32_t inputs;
	uint32_t outputs;
};

struct reach_link {
	uint32_t from;
	uint32_t to;
};

static void
gpr_graph_open(struct gpr_pkt *p, uint32_t sg, uint32_t dir, const struct reach_module *m,
    unsigned num_mods, const struct reach_link *links, unsigned num_links)
{
	gpr_begin(p, OUR_PORT, APM_IID, OP_GRAPH_OPEN);
	uint32_t cmd = gpr_cmd_begin(p);

	uint32_t at = gpr_param_begin(p, APM_IID, 0x08001001);
	gpr_put32(p, 1);
	gpr_put32(p, sg);
	gpr_put32(p, 3);
	gpr_put32(p, 0x0800100e); gpr_put32(p, 4); gpr_put32(p, 2);
	gpr_put32(p, 0x0800100f); gpr_put32(p, 4); gpr_put32(p, dir);
	gpr_put32(p, 0x08001010); gpr_put32(p, 4); gpr_put32(p, 1);
	gpr_param_end(p, at);

	at = gpr_param_begin(p, APM_IID, 0x08001000);
	gpr_put32(p, 1);
	gpr_put32(p, sg);
	gpr_put32(p, 4);
	gpr_put32(p, 0x08001011); gpr_put32(p, 8); gpr_put32(p, 1); gpr_put32(p, 0x0b001001);
	gpr_put32(p, 0x08001012); gpr_put32(p, 4); gpr_put32(p, 1);
	gpr_put32(p, 0x08001013); gpr_put32(p, 4); gpr_put32(p, 8192);
	gpr_put32(p, 0x08001014); gpr_put32(p, 4); gpr_put32(p, 2);
	gpr_param_end(p, at);

	at = gpr_param_begin(p, APM_IID, 0x08001002);
	gpr_put32(p, 1);
	gpr_put32(p, sg);
	gpr_put32(p, sg);
	gpr_put32(p, num_mods);
	for (unsigned i = 0; i < num_mods; i++) {
		gpr_put32(p, m[i].module);
		gpr_put32(p, m[i].iid);
	}
	gpr_param_end(p, at);

	at = gpr_param_begin(p, APM_IID, 0x08001003);
	gpr_put32(p, num_mods);
	for (unsigned i = 0; i < num_mods; i++) {
		gpr_put32(p, m[i].iid);
		gpr_put32(p, 1);
		gpr_put32(p, 0x08001015);
		gpr_put32(p, 8);
		gpr_put32(p, m[i].inputs);
		gpr_put32(p, m[i].outputs);
	}
	gpr_param_end(p, at);

	at = gpr_param_begin(p, APM_IID, 0x08001004);
	gpr_put32(p, num_links);
	for (unsigned i = 0; i < num_links; i++) {
		gpr_put32(p, links[i].from);
		gpr_put32(p, 1);
		gpr_put32(p, links[i].to);
		gpr_put32(p, 2);
	}
	gpr_param_end(p, at);

	gpr_cmd_end(p, cmd);
	gpr_finish(p);
}

bool
annibale_audio_reach_send_cmd(const void *raw_pkt, uint32_t raw_len, const char *descr,
    uint32_t *rsp_opcode, uint32_t *rsp_words, uint32_t max_words)
{
	const uint32_t max_oob_len = 40u + (BUFFER_BYTES - CMD_OFFSET);
	if (reach_buffer == NULL || raw_pkt == NULL || raw_len < 24u || raw_len > max_oob_len) {
		return false;
	}
	const uint8_t *raw = (const uint8_t *)raw_pkt;
	struct gpr_pkt p;
	p.buf = p.inline_buf;
	p.cap = (uint32_t)sizeof(p.inline_buf);
	p.len = 0;
	p.overflow = false;

	lck_mtx_lock(cmd_oob_lock);
	if (raw_len > 512u) {
		uint32_t payload_len = raw_len >= 40u ? raw_len - 40u : 0u;
		if (raw_len < 40u || map_handle == 0 || payload_len > BUFFER_BYTES - CMD_OFFSET) {
			lck_mtx_unlock(cmd_oob_lock);
			return false;
		}
		for (uint32_t i = 0; i < payload_len; i++) {
			reach_buffer[CMD_OFFSET + i] = raw[40u + i];
		}
		__builtin_arm_dsb(0xf);
		uint64_t at_addr = dsp_address + CMD_OFFSET;
		uint32_t hdr[4] = {
			(uint32_t)at_addr,
			(uint32_t)(at_addr >> 32),
			map_handle,
			payload_len
		};
		memcpy(p.buf, raw, 24u);
		memcpy(p.buf + 24u, hdr, sizeof(hdr));
		p.len = 40u;
		gpr_finish(&p);
	} else {
		memcpy(p.buf, raw, raw_len);
		p.len = raw_len;
		if (p.len <= BUFFER_BYTES - CMD_OFFSET) {
			for (uint32_t i = 0; i < p.len; i++) {
				reach_buffer[CMD_OFFSET + i] = p.buf[i];
			}
			__builtin_arm_dsb(0xf);
		}
	}

	uint32_t request_opcode = 0;
	memcpy(&request_opcode, p.buf + 20, sizeof(request_opcode));
	/* DSP startup can delay the shared-buffer mapping. Use the full control timeout for it. */
	bool long_control = request_opcode == APM_CMD_GET_SPF_STATE || request_opcode == OP_MEM_MAP || raw_len > 512u;
	bool graph_control = (request_opcode == OP_GRAPH_STOP || request_opcode == OP_GRAPH_FLUSH);
#if defined(KERNEL)
	/* Full-duplex VoiceChat/PhoneCall/PlayAndRecord opens/closes SG_MIC/SG_CAPTURE while SG_PLAY streams. */
	if (annibale_platform_is_waffle() &&
	    (request_opcode == OP_GRAPH_OPEN || request_opcode == OP_GRAPH_PREPARE ||
	     request_opcode == OP_GRAPH_START || request_opcode == OP_GRAPH_CLOSE)) {
		graph_control = true;
	}
#endif
	uint32_t wait_ms = long_control ? 5000u : (graph_control ? 1000u : 250u);
	uint32_t rop = 0;
	uint32_t rwords[16] = { 0 };
	bool ok = annibale_adsp_gpr_send(p.buf, p.len, wait_ms, &rop, rwords, 16);
	lck_mtx_unlock(cmd_oob_lock);

	if (rsp_opcode != NULL) {
		*rsp_opcode = rop;
	}
	if (rsp_words != NULL && max_words > 0) {
		memcpy(rsp_words, rwords, MIN(max_words, 16u) * 4u);
	}
	if (descr != NULL && strcmp(descr, "WRITE (AUDIO_PERIOD)") != 0) {
		uint32_t tok = 0;
		memcpy(&tok, p.buf + 16, 4);
		say("APM command '%s' (len %u, token %u) -> ok %u rsp %#x first %#x second %#x\n",
		    descr, p.len, tok, ok, rop, rwords[0], rwords[1]);
	}
	return ok;
}

static bool
gpr_send_command(struct gpr_pkt *p, const char *descr)
{
	if (p->overflow) {
		say("APM command '%s' overflowed GPR packet buffer (cap %u)\n", descr != NULL ? descr : "?", p->cap);
		return false;
	}
	uint32_t opcode = 0;
	return annibale_audio_reach_send_cmd(p->buf, p->len, descr, &opcode, NULL, 0) &&
	    opcode == GPR_BASIC_RSP_RESULT;
}

/* Send an arbitrarily large APM_CMD_SET_CFG payload (up to 16 KiB via OOB shared memory). */
bool
annibale_audio_reach_send_cfg_blob(uint32_t dst_port, const void *cfg_body, uint32_t cfg_len,
    const char *descr)
{
	const uint32_t max_body = BUFFER_BYTES - CMD_OFFSET;
	if (cfg_body == NULL || cfg_len == 0 || cfg_len > max_body) {
		return false;
	}
	uint32_t total = 40u + cfg_len;
	uint8_t *heap_buf = kalloc_data(total, Z_WAITOK);
	if (heap_buf == NULL) {
		return false;
	}
	struct gpr_pkt p;
	gpr_begin_buf(&p, heap_buf, total, OUR_PORT, dst_port, OP_SET_CFG);
	uint32_t cmd = gpr_cmd_begin(&p);
	gpr_put_bytes(&p, cfg_body, cfg_len);
	gpr_cmd_end(&p, cmd);
	gpr_finish(&p);
	bool ok = gpr_send_command(&p, descr);
	kfree_data(heap_buf, total);
	return ok;
}

static bool
gpr_graph_cmd(uint32_t opcode, uint32_t sg, const char *descr)
{
	struct gpr_pkt p;
	gpr_begin(&p, OUR_PORT, APM_IID, opcode);
	uint32_t cmd = gpr_cmd_begin(&p);
	uint32_t at = gpr_param_begin(&p, APM_IID, 0x08001005);
	gpr_put32(&p, 1);
	gpr_put32(&p, sg);
	gpr_param_end(&p, at);
	gpr_cmd_end(&p, cmd);
	gpr_finish(&p);
	return gpr_send_command(&p, descr);
}

bool
annibale_audio_reach_dma_info(volatile uint8_t **va_out, uint64_t *pa_out,
    uint64_t *dsp_addr_out, uint32_t *map_handle_out)
{
	if (reach_buffer == NULL) {
		return false;
	}
	if (va_out != NULL) {
		*va_out = reach_buffer;
	}
	if (pa_out != NULL) {
		*pa_out = buffer_pa;
	}
	if (dsp_addr_out != NULL) {
		*dsp_addr_out = dsp_address;
	}
	if (map_handle_out != NULL) {
		*map_handle_out = map_handle;
	}
	return true;
}

/* GPR channel publication can precede APM port registration. Graph setup requires SPF Ready. */
static bool
wait_for_spf_ready(struct gpr_pkt *p)
{
	uint64_t deadline = 0;
	clock_interval_to_deadline(8000u, NSEC_PER_MSEC, &deadline);
	if (annibale_platform_is_waffle()) {
		/* On Waffle SM8650, APM registers its GPR port slightly after GLINK publication;
		 * settle 200 ms before attempt 0 so try 1 succeeds without a spurious timeout log. */
		uint64_t settle = 0;
		clock_interval_to_deadline(200u, NSEC_PER_MSEC, &settle);
		if (settle > deadline) settle = deadline;
		assert_wait_deadline((event_t)&gpr_token, THREAD_UNINT, settle);
		thread_block(THREAD_CONTINUE_NULL);
	}
	for (;;) {
		uint64_t now = 0, remaining_ns = 0;
		clock_get_uptime(&now);
		if (now >= deadline) return false;
		absolutetime_to_nanoseconds(deadline - now, &remaining_ns);
		uint32_t wait_ms = (uint32_t)(remaining_ns / NSEC_PER_MSEC);
		if (wait_ms == 0) return false;
		/* Cap each in-band query so a packet dropped before APM registers its port retries promptly. */
		uint32_t attempt_ms = wait_ms > 200u ? 200u : wait_ms;

		gpr_begin(p, OUR_PORT, APM_IID, APM_CMD_GET_SPF_STATE);
		gpr_finish(p);
		uint32_t rop = 0, rwords[2] = { ~0u, ~0u };
		/* The 24-byte query is in-band and does not refer to the shared OOB buffer. */
		bool ok = annibale_adsp_gpr_send(p->buf, p->len, attempt_ms, &rop, rwords, 2);
		uint32_t tok = 0;
		memcpy(&tok, p->buf + 16, sizeof(tok));
		say("APM command '%s' (len %u, token %u) -> ok %u rsp %#x first %#x second %#x\n",
		    "GET_SPF_STATE", p->len, tok, ok, rop, rwords[0], rwords[1]);
		clock_get_uptime(&now);
		if (now >= deadline) return false;

		if (ok && rop == APM_CMD_RSP_GET_SPF_STATE) {
			if (rwords[0] == APM_SPF_STATE_READY) return true;
			if (rwords[0] != APM_SPF_STATE_NOT_READY) return false;
		} else if (!ok && rop == 0) {
			/* No reply arrived within attempt_ms; resend after the retry interval. */
		} else if (rop != GPR_BASIC_RSP_RESULT || rwords[0] != APM_CMD_GET_SPF_STATE ||
		    rwords[1] != AR_ENOTEXIST) {
			return false;
		}

		uint64_t retry_deadline = 0;
		clock_interval_to_deadline(50u, NSEC_PER_MSEC, &retry_deadline);
		if (retry_deadline > deadline) retry_deadline = deadline;
		assert_wait_deadline((event_t)&gpr_token, THREAD_UNINT, retry_deadline);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

/*
 * PRM votes for the speaker's interface, as Linux's q6prm (2026-12-18, GPT's ACDB read): the LPASS core, then
 * secondary MI2S's internal bit clock (DSP clock 0x102, SEC_MI2S_IBIT) at 48 kHz x 2 x 32 bit = 3.072 MHz. The K90 got
 * by without; here it is asked for unless reach_ibit=0, and a refusal is only logged.
 */
#define REACH_PRM_IID                   2u
#define REACH_PRM_CMD_REQUEST_HW_RSC    0x0100100fu
#define REACH_PRM_CMD_RSP_REQUEST_HW_RSC 0x02001002u
static void
reach_prm_vote(struct gpr_pkt *p, uint32_t param, const uint32_t *words, unsigned count, const char *descr)
{
	uint32_t rop = 0, rwords[2] = { 0, 0 };

	gpr_begin(p, OUR_PORT, REACH_PRM_IID, REACH_PRM_CMD_REQUEST_HW_RSC);
	uint32_t cmd = gpr_cmd_begin(p);
	uint32_t at = gpr_param_begin(p, REACH_PRM_IID, param);
	for (unsigned i = 0; i < count; i++) {
		gpr_put32(p, words[i]);
	}
	gpr_set32(p, at + 8, p->len - at - 16u);        /* the payload's own size, no padding (q6prm) */
	gpr_cmd_end(p, cmd);
	gpr_finish(p);
	bool ok = annibale_audio_reach_send_cmd(p->buf, p->len, descr, &rop, rwords, 2);
	say("PRM %s -> ok %u rsp %#x (%#x %#x)%s\n", descr, ok, rop, rwords[0], rwords[1],
	    ok && rop == REACH_PRM_CMD_RSP_REQUEST_HW_RSC ? "" : ": not granted");
}

static uint32_t
reach_desired_sink_bits(void)
{
	uint32_t sink_bits = 32u;
	(void)PE_parse_boot_argn("reach_bits", &sink_bits, sizeof(sink_bits));
	if (sink_bits != 16u && sink_bits != 24u && sink_bits != 32u) {
		sink_bits = 32u;
	}
	return sink_bits;
}

static void
reach_prm_votes(struct gpr_pkt *p, uint32_t sink_bits)
{
	uint32_t want = 1;
	(void)PE_parse_boot_argn("reach_ibit", &want, sizeof(want));
	if (want == 0) {
		return;
	}
	static const uint32_t core[] = { 1u };                                  /* Q6PRM_HW_CORE_ID_LPASS */
	const uint32_t bclk_hz = (sink_bits == 16u) ? 1536000u : 3072000u;
	const uint32_t ibit[] = { 1u, 0x102u, bclk_hz, 1u, 0u };                /* one clock, COUPLE_NO, ROOT_DEFAULT */
	reach_prm_vote(p, 0x08001032u, core, 1, "REQ LPASS CORE (speaker)");
	reach_prm_vote(p, 0x0800102cu, ibit, 5,
	    sink_bits == 16u ? "REQ SEC_MI2S_IBIT 1.536 MHz" : "REQ SEC_MI2S_IBIT 3.072 MHz");
}

/* Build AudioReach APM Playback Graphs */
static bool send_audio_period(uint32_t slot);
static bool queue_audio_period_async(uint32_t slot);

static bool
build_audioreach_graphs(void)
{
	static const struct reach_module speaker_mods[] = {
		{ MOD_I2S_SINK, IID_SPEAKER_I2S, 1, 0 }
	};
	static const struct reach_module play_mods[] = {
		{ MOD_WR_SHMEM, IID_PLAY_SHMEM, 0, 1 },
		{ MOD_PCM_DEC, IID_PLAY_DEC, 1, 1 },
		{ MOD_PCM_CNV, IID_PLAY_CNV, 1, 1 }
	};
	static const struct reach_link play_links[] = {
		{ IID_PLAY_SHMEM, IID_PLAY_DEC },
		{ IID_PLAY_DEC, IID_PLAY_CNV },
		{ IID_PLAY_CNV, IID_SPEAKER_I2S }
	};
#if defined(KERNEL)
	static const struct reach_module play_mods_nxp[] = {
		{ MOD_WR_SHMEM, IID_PLAY_SHMEM, 0, 1 },
		{ MOD_PCM_DEC, IID_PLAY_DEC, 1, 1 },
		{ MOD_PCM_CNV, IID_PLAY_CNV, 1, 1 },
		{ MOD_NXP_SPKR_PROT, IID_PLAY_NXP, 1, 1 }
	};
	static const struct reach_link play_links_nxp[] = {
		{ IID_PLAY_SHMEM, IID_PLAY_DEC },
		{ IID_PLAY_DEC, IID_PLAY_CNV },
		{ IID_PLAY_CNV, IID_PLAY_NXP },
		{ IID_PLAY_NXP, IID_SPEAKER_I2S }
	};
#endif

	struct gpr_pkt p;
	uint32_t rop = 0;
	uint32_t rwords[4] = { 0 };

	/* 0. Query SPF state */
	if (!wait_for_spf_ready(&p)) return false;

	/* 1. Map contiguous 64 KiB buffer [0xcf66f000, 0xcf67f000) to ADSP */
	gpr_begin(&p, OUR_PORT, APM_IID, OP_MEM_MAP);
	gpr_put16(&p, 3);
	gpr_put16(&p, 1);
	gpr_put32(&p, 0);
	gpr_put32(&p, (uint32_t)dsp_address);
	gpr_put32(&p, (uint32_t)(dsp_address >> 32));
	gpr_put32(&p, BUFFER_BYTES);
	gpr_finish(&p);
	rop = 0;
	rwords[0] = 0;
	if (!annibale_audio_reach_send_cmd(p.buf, p.len, "MEM_MAP", &rop, rwords, 4) ||
	    rop != OP_MEM_MAP_DONE || rwords[0] == 0) return false;
	map_handle = rwords[0];
	say("OP_MEM_MAP_DONE: dsp_address=%#llx size=%#x map_handle=%#x\n",
	    dsp_address, BUFFER_BYTES, map_handle);

	const uint32_t sink_bits = reach_desired_sink_bits();
	reach_prm_votes(&p, sink_bits);

	/* 2. Open SG_SPEAKER */
	gpr_graph_open(&p, SG_SPEAKER, 1, speaker_mods, 1, NULL, 0);
	if (!gpr_send_command(&p, "OPEN SG_SPEAKER (0x4005)")) return false;

	/* 3. Configure I2S sink (secondary MI2S, 48 kHz 16/24/32-bit stereo) */
	gpr_begin(&p, OUR_PORT, APM_IID, OP_SET_CFG);
	uint32_t cmd = gpr_cmd_begin(&p);
	/* PARAM_ID_I2S_INTF_CFG: LPAIF, secondary, data line (1 = SD0, 2 = SD1; boot-arg reach_sd=), WS
	 * from the LPASS. The K90's amplifiers listen on SD1; the OnePlus 12 has SD0 (GPIO122) and SD1
	 * (GPIO124) both set up in its device tree and the line is in ColorOS's ACDB, so it is tried. */
	uint32_t sd_line = 2;
	(void)PE_parse_boot_argn("reach_sd", &sd_line, sizeof(sd_line));
	if (sd_line < 1 || sd_line > 8) {
		sd_line = 2;
	}
	const uint16_t slot_bits = (sink_bits == 16u) ? 16u : 32u;
	say("I2S sink: secondary MI2S, data line %u (1 = SD0, 2 = SD1), %u-bit media (%u-bit slot)\n",
	    sd_line, sink_bits, slot_bits);
	uint32_t at = gpr_param_begin(&p, IID_SPEAKER_I2S, 0x08001019);
	gpr_put32(&p, 0); gpr_put32(&p, 1); gpr_put16(&p, (uint16_t)sd_line); gpr_put16(&p, 1);
	gpr_param_end(&p, at);
	at = gpr_param_begin(&p, IID_SPEAKER_I2S, 0x08001018);
	gpr_put32(&p, 1);
	gpr_param_end(&p, at);
	at = gpr_param_begin(&p, IID_SPEAKER_I2S, 0x08001017);
	gpr_put32(&p, RATE); gpr_put16(&p, (uint16_t)sink_bits); gpr_put16(&p, CHANNELS); gpr_put32(&p, 1);
	gpr_param_end(&p, at);
	gpr_cmd_end(&p, cmd);
	gpr_finish(&p);
	if (!gpr_send_command(&p, "SET_CFG I2S SINK")) return false;
#if defined(KERNEL)
	if (annibale_platform_is_waffle()) {
		uint32_t acdb_extra = 0u;
		(void)PE_parse_boot_argn("reach_acdb_extra", &acdb_extra, sizeof(acdb_extra));
		if (acdb_extra != 0u) {
			/* ColorOS acdb_cal.acdb IID 0x42c8 extra params (non-fatal if rejected by minimal graph). */
			gpr_begin(&p, OUR_PORT, APM_IID, OP_SET_CFG);
			cmd = gpr_cmd_begin(&p);
			at = gpr_param_begin(&p, IID_SPEAKER_I2S, 0x0800113cu);
			gpr_put32(&p, 0); gpr_put32(&p, 0); gpr_put32(&p, 0); gpr_put32(&p, 0);
			gpr_param_end(&p, at);
			at = gpr_param_begin(&p, IID_SPEAKER_I2S, 0x08001176u);
			gpr_put32(&p, 0);
			gpr_param_end(&p, at);
			gpr_cmd_end(&p, cmd);
			gpr_finish(&p);
			(void)gpr_send_command(&p, "SET_CFG I2S SINK (waffle ACDB extra)");
		}
	}
#endif

	/* 4. Open SG_PLAY */
	bool nxp_active = false;
#if defined(KERNEL)
	if (annibale_platform_is_waffle()) {
		uint32_t want_nxp = 0u;
		(void)PE_parse_boot_argn("reach_nxp", &want_nxp, sizeof(want_nxp));
		if (want_nxp != 0u) {
			/* Register NXP SpeakerBoost v4 RX/TX dynamic CAPIv2 modules with SPF AMDB (best-effort). */
			static const struct {
				uint32_t mod_id;
				const char *filename;
				const char *tag;
			} nxp_amdb_mods[] = {
				{ MOD_NXP_SPKR_PROT, "libtfadsp_sb4_0_rx.so", "capi_tfadsp_rx" },
				{ MOD_NXP_SPKR_PROT_TX, "libtfadsp_sb4_0_tx.so", "capi_tfadsp_tx" },
			};
			for (unsigned mi = 0; mi < sizeof(nxp_amdb_mods) / sizeof(nxp_amdb_mods[0]); mi++) {
				const char *fn = nxp_amdb_mods[mi].filename;
				const char *tg = nxp_amdb_mods[mi].tag;
				uint32_t fn_len = (uint32_t)strlen(fn) + 1u;
				uint32_t tg_len = (uint32_t)strlen(tg) + 1u;
				gpr_begin(&p, OUR_PORT, AMDB_IID, AMDB_CMD_REGISTER_MODULES);
				gpr_put32(&p, 0u);                  /* payload_address_lsw (in-band) */
				gpr_put32(&p, 0u);                  /* payload_address_msw */
				gpr_put32(&p, 0u);                  /* mem_map_handle */
				uint32_t amdb_sz_off = p.len;
				gpr_put32(&p, 0u);                  /* payload_size (patched below) */
				uint32_t amdb_body = p.len;
				gpr_put32(&p, 1u);                  /* num_modules */
				gpr_put32(&p, 2u);                  /* module_type = AMDB_MODULE_TYPE_GENERIC */
				gpr_put32(&p, nxp_amdb_mods[mi].mod_id);
				gpr_put32(&p, 2u);                  /* interface_type = CAPI */
				gpr_put32(&p, fn_len);
				for (uint32_t fi = 0; fi < fn_len; fi++) gpr_put8(&p, (uint8_t)fn[fi]);
				while ((p.len - amdb_body) & 3u) gpr_put8(&p, 0u);
				gpr_put32(&p, tg_len);
				for (uint32_t ti = 0; ti < tg_len; ti++) gpr_put8(&p, (uint8_t)tg[ti]);
				while ((p.len - amdb_body) & 3u) gpr_put8(&p, 0u);
				uint32_t amdb_sz = p.len - amdb_body;
				memcpy(p.buf + amdb_sz_off, &amdb_sz, 4u);
				gpr_finish(&p);
				(void)gpr_send_command(&p, mi == 0 ? "AMDB_REG NXP 0x1700b911" : "AMDB_REG NXP 0x1700b912");
			}
			gpr_graph_open(&p, SG_PLAY, 2, play_mods_nxp, 4, play_links_nxp, 4);
			if (gpr_send_command(&p, "OPEN SG_PLAY (0x4001 + NXP 0x1700b911)")) {
				nxp_active = true;
				say("audioreach: NXP 0x1700b911 (IID %#x) inserted in SG_PLAY\n", IID_PLAY_NXP);
			} else {
				say("audioreach: OPEN SG_PLAY with NXP 0x1700b911 failed; falling back to standard SG_PLAY\n");
			}
		}
	}
#endif
	if (!nxp_active) {
		gpr_graph_open(&p, SG_PLAY, 2, play_mods, 3, play_links, 3);
		if (!gpr_send_command(&p, "OPEN SG_PLAY (0x4001)")) return false;
	}

	/* The shared-memory endpoint needs its input format before PREPARE. */
	gpr_begin(&p, OUR_PORT, IID_PLAY_SHMEM, OP_SET_CFG);
	cmd = gpr_cmd_begin(&p);
	at = gpr_param_begin(&p, IID_PLAY_SHMEM, 0x0800100c);
	gpr_put32(&p, 1); gpr_put32(&p, 0x09001000); gpr_put32(&p, 18);
	gpr_put32(&p, RATE);
	gpr_put16(&p, 16); gpr_put16(&p, 1); gpr_put16(&p, 16); gpr_put16(&p, 15);
	gpr_put16(&p, 1); gpr_put16(&p, CHANNELS);
	gpr_put8(&p, 1); gpr_put8(&p, 2);
	gpr_param_end(&p, at);
	gpr_cmd_end(&p, cmd);
	gpr_finish(&p);
	if (!gpr_send_command(&p, "SET_CFG WR_SHMEM PCM input")) return false;

	/* CNV converts Q15 input to Q15 (16-bit), Q23 in 32-bit slot (24-bit), or Q31 (32-bit). */
	gpr_begin(&p, OUR_PORT, APM_IID, OP_SET_CFG);
	cmd = gpr_cmd_begin(&p);
	const uint32_t pcm_iids[] = { IID_PLAY_DEC, IID_PLAY_CNV };
	for (unsigned i = 0; i < 2; i++) {
		const uint16_t bit_width = pcm_iids[i] == IID_PLAY_CNV ? (uint16_t)sink_bits : 16u;
		const uint16_t sample_bits = pcm_iids[i] == IID_PLAY_CNV ? slot_bits : 16u;
		const uint16_t q_factor = pcm_iids[i] == IID_PLAY_CNV ? (uint16_t)(sink_bits - 1u) : 15u;
		const uint16_t interleaved = pcm_iids[i] == IID_PLAY_CNV ? 3u : 1u;
		at = gpr_param_begin(&p, pcm_iids[i], 0x08001008);
		gpr_put32(&p, 1); gpr_put32(&p, 0x09001000); gpr_put32(&p, 18);
		gpr_put16(&p, bit_width); gpr_put16(&p, 1); gpr_put16(&p, sample_bits); gpr_put16(&p, q_factor);
		gpr_put16(&p, 1); gpr_put16(&p, interleaved); gpr_put16(&p, 0); gpr_put16(&p, CHANNELS);
		gpr_put8(&p, 1); gpr_put8(&p, 2);
		gpr_param_end(&p, at);
	}
	gpr_cmd_end(&p, cmd);
	gpr_finish(&p);
	if (!gpr_send_command(&p, "SET_CFG PCM_DEC & CNV")) return false;

#if defined(KERNEL)
	if (nxp_active) {
		if (annibale_audio_reach_send_cfg_blob(APM_IID, waffle_nxp_cal_blob,
		    (uint32_t)sizeof(waffle_nxp_cal_blob), "SET_CFG NXP 0x1700b911 (18 params)")) {
			say("audioreach: NXP 0x1700b911 calibration applied (%u params, %u bytes)\n",
			    WAFFLE_NXP_CAL_PARAM_COUNT, (uint32_t)sizeof(waffle_nxp_cal_blob));
		} else {
			say("audioreach: NXP 0x1700b911 calibration SET_CFG failed (%u params, %u bytes); continuing\n",
			    WAFFLE_NXP_CAL_PARAM_COUNT, (uint32_t)sizeof(waffle_nxp_cal_blob));
		}
	}
#endif

	/* 6. Start Subgraphs */
	if (!gpr_graph_cmd(OP_GRAPH_PREPARE, SG_SPEAKER, "PREPARE SG_SPEAKER")) return false;
	if (!gpr_graph_cmd(OP_GRAPH_START, SG_SPEAKER, "START SG_SPEAKER")) return false;
	if (!gpr_graph_cmd(OP_GRAPH_PREPARE, SG_PLAY, "PREPARE SG_PLAY")) return false;
	if (!gpr_graph_cmd(OP_GRAPH_START, SG_PLAY, "START SG_PLAY")) return false;

	/* Prime smart amplifiers with cold calibration while BCLK is active, then hold in low-power standby */
#if defined(KERNEL)
	for (uint32_t s = 0; s < IN_FLIGHT; s++) {
		if (reach_buffer != NULL) {
			bzero(__DEVOLATILE(void *, reach_buffer + s * PERIOD_BYTES), PERIOD_BYTES);
		}
		(void)queue_audio_period_async(s);
	}
#elif defined(AUDIOREACH_ROUTING_TEST)
	for (uint32_t s = 0; s < 4; s++) {
		if (reach_buffer != NULL) {
			bzero(__DEVOLATILE(void *, reach_buffer + s * PERIOD_BYTES), PERIOD_BYTES);
		}
		(void)send_audio_period(s);
	}
#endif
	/* Waffle configures the TFA9874 cold. The first real stream supplies BCLK. */
#if defined(KERNEL)
	if (!annibale_platform_is_waffle())
#endif
	{
		(void)annibale_audio_amp_power(true);
		(void)annibale_audio_amp_power(false);
	}
#if defined(KERNEL)
	uint32_t wait_iters = 0;
	while (__atomic_load_n(&in_flight_mask, __ATOMIC_ACQUIRE) != 0) {
		if (++wait_iters > 30) {
			say("audioreach: waiting for warmup inflight timed out after 300 ms, clearing\n");
			__atomic_store_n(&in_flight_mask, 0, __ATOMIC_RELEASE);
			break;
		}
		assert_wait_timeout((event_t)__DEVOLATILE(void *, &in_flight_mask), THREAD_UNINT, 10, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
#endif

	say("AudioReach graphs SG_PLAY (0x4001) & SG_SPEAKER (0x4005) initialized and started\n");
	return true;
}

/* Transmit 20 ms PCM period to ADSP */
static bool
send_audio_period(uint32_t slot)
{
	struct gpr_pkt p;
	uint64_t period_addr = dsp_address + (uint64_t)slot * PERIOD_BYTES;

	__builtin_arm_dsb(0xf);
	gpr_begin(&p, OUR_PORT, IID_PLAY_SHMEM, OP_WRITE);
	gpr_put32(&p, (uint32_t)period_addr);
	gpr_put32(&p, (uint32_t)(period_addr >> 32));
	gpr_put32(&p, map_handle);
	gpr_put32(&p, PERIOD_BYTES);
	gpr_put32(&p, 0); gpr_put32(&p, 0); gpr_put32(&p, 0);
	/* V2 includes the metadata address, map handle and size even without metadata. */
	for (unsigned i = 0; i < 4; i++) gpr_put32(&p, 0);
	gpr_finish(&p);
	uint32_t opcode = 0, words[8] = { 0 };
	if (!annibale_audio_reach_send_cmd(p.buf, p.len, "WRITE (AUDIO_PERIOD)", &opcode, words, 8) ||
	    opcode != OP_WRITE_DONE || words[0] != (uint32_t)period_addr ||
	    words[1] != (uint32_t)(period_addr >> 32) || words[2] != map_handle || words[3] != 0 || words[7] != 0) {
		return false;
	}
	reach_sent_count++;
	reach_done_count++;
	/* Confirm the first completed period, then sample progress once per second. */
	if (reach_done_count == 1 || reach_done_count % 50 == 0) {
		say("PCM periods: slot %u sent %u done %u\n", slot, reach_sent_count, reach_done_count);
	}
	return true;
}

bool
annibale_audio_reach_is_active(void)
{
	return __atomic_load_n(&reach_stream_active, __ATOMIC_RELAXED) ||
	    __atomic_load_n(&in_flight_mask, __ATOMIC_RELAXED) != 0;
}

bool
annibale_audio_reach_is_streaming(void)
{
	return __atomic_load_n(&reach_streaming, __ATOMIC_ACQUIRE);
}

void
annibale_audio_reach_wake(void)
{
	__atomic_add_fetch(&reach_vol_wake_gen, 1u, __ATOMIC_RELEASE);
	if (reach_buffer != NULL) {
		thread_wakeup((event_t)__DEVOLATILE(void *, &in_flight_mask));
	}
}

extern bool annibale_mic_gpr_event(uint32_t src_port, uint32_t dst_port, uint32_t opcode,
    const void *payload, uint32_t len);

static bool
reach_gpr_event(uint32_t src_port, uint32_t dst_port, uint32_t opcode,
    uint32_t token __unused, const void *payload, uint32_t len)
{
	if (annibale_mic_gpr_event(src_port, dst_port, opcode, payload, len)) {
		return true;
	}
	if (src_port != IID_PLAY_SHMEM || dst_port != OUR_PORT || opcode != OP_WRITE_DONE) {
		return false;
	}
	bool recovering = __atomic_load_n(&reach_recovering, __ATOMIC_ACQUIRE);
	if (payload == NULL || len < 32) {
		if (!recovering) {
			__atomic_store_n(&reach_write_failed, true, __ATOMIC_RELEASE);
		}
		thread_wakeup((event_t)__DEVOLATILE(void *, &in_flight_mask));
		return true;
	}
	uint32_t words[8];
	memcpy(words, payload, sizeof(words));
	uint64_t done_addr = ((uint64_t)words[1] << 32) | words[0];
	bool addr_ok = (words[2] == map_handle &&
	    done_addr >= dsp_address && done_addr < dsp_address + (uint64_t)SLOTS * PERIOD_BYTES &&
	    ((done_addr - dsp_address) % PERIOD_BYTES) == 0);
	if (!addr_ok || words[3] != 0 || words[7] != 0) {
		if (recovering) {
			/* STOP/FLUSH returns queued buffers with non-zero flush status; clear slots cleanly. */
			if (addr_ok) {
				uint32_t slot = (uint32_t)((done_addr - dsp_address) / PERIOD_BYTES);
				lck_spin_lock(audio_spin_lock);
				in_flight_mask &= ~(1u << slot);
				lck_spin_unlock(audio_spin_lock);
			}
			thread_wakeup((event_t)__DEVOLATILE(void *, &in_flight_mask));
			return true;
		}
		__atomic_store_n(&reach_write_failed, true, __ATOMIC_RELEASE);
		thread_wakeup((event_t)__DEVOLATILE(void *, &in_flight_mask));
		return true;
	}

	uint32_t slot = (uint32_t)((done_addr - dsp_address) / PERIOD_BYTES);
	uint32_t done = 0, sent = 0;
	lck_spin_lock(audio_spin_lock);
	in_flight_mask &= ~(1u << slot);
	done = ++reach_done_count;
	sent = reach_sent_count;
	lck_spin_unlock(audio_spin_lock);

	if (done == 1 || done % 50 == 0) {
		say("PCM periods: slot %u sent %u done %u\n", slot, sent, done);
	}
	thread_wakeup((event_t)__DEVOLATILE(void *, &in_flight_mask));
	return true;
}

static bool
queue_audio_period_async(uint32_t slot)
{
	struct gpr_pkt p;
	uint64_t period_addr = dsp_address + (uint64_t)slot * PERIOD_BYTES;

	__builtin_arm_dsb(0xf);
	gpr_begin(&p, OUR_PORT, IID_PLAY_SHMEM, OP_WRITE);
	gpr_put32(&p, (uint32_t)period_addr);
	gpr_put32(&p, (uint32_t)(period_addr >> 32));
	gpr_put32(&p, map_handle);
	gpr_put32(&p, PERIOD_BYTES);
	gpr_put32(&p, 0); gpr_put32(&p, 0); gpr_put32(&p, 0);
	for (unsigned i = 0; i < 4; i++) gpr_put32(&p, 0);
	gpr_finish(&p);

	lck_spin_lock(audio_spin_lock);
	in_flight_mask |= (1u << slot);
	lck_spin_unlock(audio_spin_lock);

	if (!annibale_adsp_gpr_send(p.buf, p.len, 0, NULL, NULL, 0)) {
		lck_spin_lock(audio_spin_lock);
		in_flight_mask &= ~(1u << slot);
		lck_spin_unlock(audio_spin_lock);
		return false;
	}
	lck_spin_lock(audio_spin_lock);
	reach_sent_count++;
	lck_spin_unlock(audio_spin_lock);
	return true;
}

/*
 * One period out of the ring. iOS stops and restarts its stream whenever the sound changes (a ringtone
 * picked after another), in the middle of a wave and of a period: what is missing is never cut to zero but
 * faded out from the last sample, and the next stream starts only with PRIME_FRAMES waiting -- or with what
 * there is, after one real period of priming -- and is faded in. Called with audio_spin_lock held.
 */
static struct {
	bool playing, fading;           /* fading: its end is being faded out; nothing new till that is done */
	int16_t last[CHANNELS];
	uint32_t faded_in;              /* frames of the stream so far, up to FADE_IN_FRAMES */
	uint64_t prime_since;           /* oldest pending sample observed by the feeder */
	uint32_t gaps;                  /* how often a stream ended or ran dry */
	bool joint;                     /* a new stream starts in the ring at joint_at, behind the rest of another */
	uint32_t joint_at;
	uint64_t submission;            /* identity of the last adjacent logical write segment */
	uint64_t written_at;            /* first successful chunk of that segment */
	uint32_t written;               /* total frames offered in that segment */
	uint64_t last_chunk_at;         /* last successful chunk, in case copying was delayed */
	uint32_t last_chunk_frames;
} stream;

static bool
take_period(int16_t *out, uint32_t frames)
{
	uint32_t available = (stream.joint ? stream.joint_at : ring_head) - ring_tail, n = 0;
	bool has_audio = false;

	if (!stream.playing) {
		/* The feeder can fill three DMA slots in one wakeup. Two calls
		 * with the same backlog do not mean a period has elapsed. */
		uint64_t now = mach_absolute_time(), age = 0;
		if (!available) {
			stream.prime_since = 0;
		} else if (!stream.prime_since) {
			stream.prime_since = now;
		} else {
			absolutetime_to_nanoseconds(now - stream.prime_since, &age);
		}
#if defined(KERNEL)
		const uint32_t prime_frames = annibale_platform_is_waffle() ?
		    (annibale_mic_is_active() ? WAFFLE_VOICE_PRIME_FRAMES : WAFFLE_PRIME_FRAMES) : PRIME_FRAMES;
#else
		const uint32_t prime_frames = PRIME_FRAMES;
#endif
		if (available >= prime_frames || (available && (stream.joint ||
		    age >= (uint64_t)PERIOD_FRAMES * NSEC_PER_SEC / RATE))) {
			stream.playing = true;
			stream.faded_in = 0;
			stream.prime_since = 0;
		}
	}
	if (stream.playing && !stream.fading) {
		n = available < frames ? available : frames;
	}
	for (uint32_t i = 0; i < n; i++, ring_tail++) {
		uint32_t at = ring_tail & RING_MASK;

		for (unsigned c = 0; c < CHANNELS; c++) {
			int32_t x = ring_storage[CHANNELS * at + c];

			if (x > 8 || x < -8) {
				has_audio = true;
			}
			if (stream.faded_in < FADE_IN_FRAMES) {
				x = x * (int32_t)stream.faded_in / (int32_t)FADE_IN_FRAMES;
			}
			out[CHANNELS * i + c] = stream.last[c] = (int16_t)x;
		}
		if (stream.faded_in < FADE_IN_FRAMES) {
			stream.faded_in++;
		}
	}
	for (uint32_t i = n; i < frames; i++) {
		uint32_t k = i - n + 1;

		for (unsigned c = 0; c < CHANNELS; c++) {
			out[CHANNELS * i + c] = !stream.playing || k >= FADE_OUT_FRAMES ? 0 :
			    (int16_t)((int32_t)stream.last[c] * (int32_t)(FADE_OUT_FRAMES - k) / (int32_t)FADE_OUT_FRAMES);
		}
	}
	if (stream.playing && n < frames) {
		/* (a fade this period has no room for goes on in the next, from the last sample given) */
		for (unsigned c = 0; c < CHANNELS; c++) {
			stream.last[c] = out[CHANNELS * (frames - 1) + c];
		}
		stream.fading = stream.last[0] != 0 || stream.last[1] != 0;
		if (!stream.fading) {
			stream.playing = false;
			stream.joint = false;
			stream.prime_since = 0;
			stream.gaps++;
		}
	}
	return has_audio;
}

/* Consume audio from ring buffer, run speaker guard, and fill DMA slot. The mute is the guard's. */
static bool
fill_period_slot(uint32_t slot, bool muted)
{
	int16_t local[PERIOD_FRAMES * CHANNELS];
	volatile int16_t *out = (volatile int16_t *)(volatile void *)(reach_buffer + slot * PERIOD_BYTES);
	bool has_audio;

	lck_spin_lock(audio_spin_lock);
	has_audio = take_period(local, PERIOD_FRAMES) && !muted;
	lck_spin_unlock(audio_spin_lock);

	/* Run speaker protection (200 Hz second-order HPF + thermal/excursion limiter) */
	annibale_guard_process(local, PERIOD_FRAMES);

	for (uint32_t s = 0; s < PERIOD_FRAMES * CHANNELS; s++) {
		out[s] = local[s];
	}
	if (annibale_audio_recording_fed()) {
		__builtin_arm_dsb(0xf);
		annibale_audio_record_fed(__DEVOLATILE(const int16_t *, out), PERIOD_FRAMES);
	}
	return has_audio;
}

#if defined(KERNEL)
/*
 * Recover a stalled AudioReach playback pipeline (e.g. missed OP_WRITE_DONE after GLINK/ADSP hiccup):
 * power down the amplifiers, STOP/FLUSH SG_PLAY and STOP SG_SPEAKER so the DSP releases queued slots,
 * reset in-flight and stream-fade state cleanly, then PREPARE/START both subgraphs.
 */
static bool
recover_audioreach_playback(void)
{
	__atomic_store_n(&reach_recovering, true, __ATOMIC_RELEASE);
	(void)annibale_audio_amp_power(false);

	if (!gpr_graph_cmd(OP_GRAPH_STOP, SG_PLAY, "STOP SG_PLAY (recover)")) {
		__atomic_store_n(&reach_recovering, false, __ATOMIC_RELEASE);
		return false;
	}
	(void)gpr_graph_cmd(OP_GRAPH_FLUSH, SG_PLAY, "FLUSH SG_PLAY (recover)");
	(void)gpr_graph_cmd(OP_GRAPH_STOP, SG_SPEAKER, "STOP SG_SPEAKER (recover)");

	/* DSP has stopped SG_PLAY and released queued buffers; reclaim slots and reset stream fade state. */
	lck_spin_lock(audio_spin_lock);
	in_flight_mask = 0;
	stream.playing = false;
	stream.fading = false;
	stream.faded_in = 0;
	stream.prime_since = 0;
	stream.joint = false;
	for (unsigned c = 0; c < CHANNELS; c++) {
		stream.last[c] = 0;
	}
	lck_spin_unlock(audio_spin_lock);

	bool restarted =
	    gpr_graph_cmd(OP_GRAPH_PREPARE, SG_SPEAKER, "PREPARE SG_SPEAKER (recover)") &&
	    gpr_graph_cmd(OP_GRAPH_START, SG_SPEAKER, "START SG_SPEAKER (recover)") &&
	    gpr_graph_cmd(OP_GRAPH_PREPARE, SG_PLAY, "PREPARE SG_PLAY (recover)") &&
	    gpr_graph_cmd(OP_GRAPH_START, SG_PLAY, "START SG_PLAY (recover)");

	__atomic_store_n(&reach_recovering, false, __ATOMIC_RELEASE);
	return restarted;
}
#endif

/* Feeder background thread with async GPR pipelining (IN_FLIGHT periods), paced by ADSP I2S1 clock */
static void
reach_feeder_thread(void *arg __unused, wait_result_t w __unused)
{
	uint32_t next = 0;
	uint32_t quiet_count = QUIET_PERIODS;
	uint32_t post_start_silence = 0;
	bool amp_powered = false;
	uint32_t amp_retry_cooldown = 0;
	uint32_t last_vol_gen = 0, vol_gen_said = 0;
	uint32_t vol_below = 18 * 8;
	bool vol_muted = false;
	bool graphs_built_on_hw = false;
	bool report_drain = false;
#if defined(KERNEL)
	uint32_t last_done = 0;
	bool stall_armed = false;
	uint64_t stall_since_ns = 0;
	uint64_t prev_active_loop_ns = 0;
	uint32_t loop_stall_logs = 0;
	uint32_t consecutive_recoveries = 0;
	uint32_t submit_retries = 0;
	bool retry_slot_pending = false;
	bool retry_slot_settling = false;
#endif

	say("feeder thread running, waiting for LPASS ADSP GPR channel...\n");
	/*
	 * 12 s was the K90's; the OnePlus 12's ADSP comes up some 40 s after boot (R15b: READY at 42.5 s, its GPR
	 * channel after that), so its feeder gave up first (R18). Up to 180 s now.
	 */
	unsigned wait = 0;
	for (; wait < 3600 && !annibale_adsp_gpr_ready(); wait++) {
		delay_for_interval(50, NSEC_PER_MSEC);
	}
	say("GPR channel %s after %u ms\n", annibale_adsp_gpr_ready() ? "ready" : "still not there", wait * 50);
	if (annibale_adsp_gpr_ready()) {
		graphs_built_on_hw = build_audioreach_graphs();
	}
#if defined(KERNEL)
	__atomic_store_n(&reach_graphs_up, graphs_built_on_hw, __ATOMIC_RELEASE);
#endif
	if (!graphs_built_on_hw) {
		__atomic_store_n(&reach_write_failed, true, __ATOMIC_RELEASE);
		__atomic_store_n(&reach_stream_active, false, __ATOMIC_RELAXED);
		__atomic_store_n(&reach_streaming, false, __ATOMIC_RELEASE);
		say("AudioReach graph setup failed; playback stopped\n");
		thread_terminate(current_thread());
		return;
	}
	for (;;) {
		if (__atomic_exchange_n(&reach_sound_wake, false, __ATOMIC_ACQ_REL)) {
			/* A fresh non-zero PCM write (ringtone/alert) keeps the amplifiers awake. */
			quiet_count = 0;
		}
#if defined(KERNEL)
		/* Keep already-powered speaker amps awake across >15 s remote pauses during full-duplex calls. */
		if (annibale_platform_is_waffle() && amp_powered && !vol_muted && annibale_mic_is_active()) {
			quiet_count = 0;
		}
#endif
		if (__atomic_load_n(&reach_write_failed, __ATOMIC_ACQUIRE)) {
			__atomic_store_n(&reach_stream_active, false, __ATOMIC_RELAXED);
			__atomic_store_n(&reach_streaming, false, __ATOMIC_RELEASE);
			(void)annibale_audio_amp_power(false);
			say("PCM completion failed; playback stopped\n");
			thread_terminate(current_thread());
			return;
		}

		uint32_t cur_wake = __atomic_load_n(&reach_vol_wake_gen, __ATOMIC_ACQUIRE);
		uint32_t cur_below = 0, cur_gen = 0;
		bool cur_muted = false;
		if (annibale_audio_volume(&cur_below, &cur_muted, &cur_gen) && cur_gen != last_vol_gen) {
			last_vol_gen = cur_gen;
			vol_below = cur_below;
			vol_muted = cur_muted;
			/* Default 3 dB under what iOS sets (override with reach_extra_db=N for A/B headroom tests). */
#if defined(KERNEL)
			annibale_guard_attenuation(vol_muted ? ANNIBALE_GUARD_SILENT : vol_below + reach_extra_db * 8u);
#else
			annibale_guard_attenuation(vol_muted ? ANNIBALE_GUARD_SILENT : vol_below + 3 * 8);
#endif
			annibale_audio_amp_set_volume(vol_below, vol_muted);
			if (vol_gen_said++ < 8) {
				say("volume %u/8 dB down, muted %u; stream gaps so far %u\n", vol_below, vol_muted, stream.gaps);
			}
		}

		uint32_t backlog = 0, inflight = 0, sent = 0, done = 0;
		bool slot_busy = false;
#if defined(KERNEL)
		uint32_t mask = 0;
#endif
		lck_spin_lock(audio_spin_lock);
		backlog = ring_head - ring_tail;
#if defined(KERNEL)
		mask = in_flight_mask;
		inflight = (uint32_t)__builtin_popcount(mask);
		slot_busy = (mask & (1u << (next % SLOTS))) != 0;
#else
		inflight = (uint32_t)__builtin_popcount(in_flight_mask);
		slot_busy = (in_flight_mask & (1u << (next % SLOTS))) != 0;
#endif
		sent = reach_sent_count;
		done = reach_done_count;
		lck_spin_unlock(audio_spin_lock);

#if defined(KERNEL)
		if (done != last_done) {
			last_done = done;
			stall_armed = false;
			consecutive_recoveries = 0;
		} else if (inflight == 0) {
			stall_armed = false;
		} else {
			uint64_t now_ticks = 0, now_ns = 0;
			clock_get_uptime(&now_ticks);
			absolutetime_to_nanoseconds(now_ticks, &now_ns);
			if (!stall_armed) {
				stall_armed = true;
				stall_since_ns = now_ns;
			} else if (now_ns - stall_since_ns >= (uint64_t)STALL_TIMEOUT_MS * NSEC_PER_MSEC) {
				if (consecutive_recoveries >= MAX_STALL_RECOVERIES) {
					__atomic_store_n(&reach_write_failed, true, __ATOMIC_RELEASE);
					__atomic_store_n(&reach_stream_active, false, __ATOMIC_RELAXED);
					__atomic_store_n(&reach_streaming, false, __ATOMIC_RELEASE);
					(void)annibale_audio_amp_power(false);
					say("PCM stall persisted after %u recoveries (mask %#x sent %u done %u); playback stopped\n",
					    MAX_STALL_RECOVERIES, mask, sent, done);
					thread_terminate(current_thread());
					return;
				}
				say("audioreach: OP_WRITE_DONE stalled >= %u ms (inflight %u mask %#x sent %u done %u); recovering (%u/%u)\n",
				    STALL_TIMEOUT_MS, inflight, mask, sent, done,
				    consecutive_recoveries + 1u, MAX_STALL_RECOVERIES);
				if (!recover_audioreach_playback()) {
					__atomic_store_n(&reach_write_failed, true, __ATOMIC_RELEASE);
					__atomic_store_n(&reach_stream_active, false, __ATOMIC_RELAXED);
					__atomic_store_n(&reach_streaming, false, __ATOMIC_RELEASE);
					(void)annibale_audio_amp_power(false);
					say("PCM stall recovery failed; playback stopped\n");
					thread_terminate(current_thread());
					return;
				}
				consecutive_recoveries++;
				uint32_t total = __atomic_add_fetch(&reach_recovery_count, 1u, __ATOMIC_RELAXED);
				say("audioreach: playback graph recovered (total recoveries %u)\n", total);
				amp_powered = false;
				quiet_count = QUIET_PERIODS;
				post_start_silence = 0;
				amp_retry_cooldown = 0;
				next = 0;
				stall_armed = false;
				submit_retries = 0;
				retry_slot_pending = false;
				retry_slot_settling = false;
				continue;
			}
		}
#endif

		bool active = (backlog > 0) || (inflight > 0) || (amp_powered && quiet_count < QUIET_PERIODS);
		bool streaming = (backlog > 0) || stream.playing || (inflight > 0 && quiet_count < 25u);
		__atomic_store_n(&reach_stream_active, active, __ATOMIC_RELAXED);
		__atomic_store_n(&reach_streaming, streaming, __ATOMIC_RELEASE);
#if defined(KERNEL)
		if (active) {
			uint64_t lt = 0, lns = 0;
			clock_get_uptime(&lt);
			absolutetime_to_nanoseconds(lt, &lns);
			if (prev_active_loop_ns != 0 && lns > prev_active_loop_ns) {
				uint64_t dt_ms = (lns - prev_active_loop_ns) / NSEC_PER_MSEC;
				if (dt_ms > 40ULL && loop_stall_logs < 16u) {
					loop_stall_logs++;
					say("feeder stall: dt=%llu ms backlog=%u inflight=%u mask=%#x\n",
					    (unsigned long long)dt_ms, backlog, inflight, mask);
				}
			}
			prev_active_loop_ns = lns;
		} else {
			prev_active_loop_ns = 0;
		}
#endif
		if (!active && report_drain) {
			struct annibale_guard_report gr;
			annibale_guard_take_report(&gr);
			say("PCM drained: sent %u done %u backlog %u inflight %u completion_error %u "
			    "limited %u least_peak_gain %u least_gain %llu peak_in %u peak_out %u "
			    "rms_blk %u fast_blk %u slow_blk %u gaps %u\n",
			    sent, done, backlog, inflight, (unsigned)__atomic_load_n(&reach_write_failed, __ATOMIC_ACQUIRE),
			    gr.limited_frames, gr.least_peak_gain, (unsigned long long)gr.least_gain,
			    gr.peak_in, gr.peak_out, gr.rms_blocks, gr.fast_blocks, gr.slow_blocks, stream.gaps);
			report_drain = false;
		}

		while (inflight < IN_FLIGHT && !slot_busy) {
			/* with the amplifiers on, silence goes out between streams: the DSP's stream never breaks off */
#if defined(KERNEL)
			bool have_work = retry_slot_pending || post_start_silence != 0 || backlog > 0 ||
			    (amp_powered && quiet_count < QUIET_PERIODS);
#else
			bool have_work = post_start_silence != 0 || backlog > 0 ||
			    (amp_powered && quiet_count < QUIET_PERIODS);
#endif
			if (!have_work) {
				break;
			}
			if (!amp_powered && !vol_muted && amp_retry_cooldown == 0) {
				bool non_silent = __atomic_load_n(&reach_sound_wake, __ATOMIC_ACQUIRE);
				if (!non_silent) {
					lck_spin_lock(audio_spin_lock);
					/* Bound spinlock hold to one period; reach_sound_wake covers deeper non-zero writes. */
					uint32_t check_frames = backlog < PERIOD_FRAMES ? backlog : PERIOD_FRAMES;
					if (ring_storage != NULL && check_frames > 0) {
						for (uint32_t i = 0; i < check_frames; i++) {
							uint32_t at = (ring_tail + i) & RING_MASK;
							int16_t l = ring_storage[2 * at];
							int16_t r = ring_storage[2 * at + 1];
							if (l > 8 || l < -8 || r > 8 || r < -8) {
								non_silent = true;
								break;
							}
						}
					}
					lck_spin_unlock(audio_spin_lock);
				}

				if (non_silent) {
					/* Pre-queue silence periods first so I2S1 BCLK is running before powering up
					 * OnePlus 12 TFA9874 amps (t74_start_pair polls T74_BF_CLKS; ~40 ms startup fits
					 * inside the 160 ms warmup window without draining the ring). */
					uint32_t warm_target = SLOTS;
#if defined(KERNEL)
					if (annibale_platform_is_waffle() && annibale_mic_is_active()) {
						warm_target = WAFFLE_DUPLEX_WARMUP_SLOTS;
					}
#endif
					for (uint32_t warm_idx = 0;
					    warm_idx < warm_target && inflight < warm_target && !slot_busy;
					    warm_idx++) {
						uint32_t warm_slot = next % SLOTS;
						if (reach_buffer != NULL) {
							bzero(__DEVOLATILE(void *, reach_buffer + warm_slot * PERIOD_BYTES), PERIOD_BYTES);
						}
						bool warm_ok = reach_sync_mode != 0 ?
						    send_audio_period(warm_slot) : queue_audio_period_async(warm_slot);
						if (!warm_ok) {
#if defined(KERNEL)
							if (annibale_platform_is_waffle() && annibale_adsp_is_hw_up() &&
							    inflight >= IN_FLIGHT) {
								say("audioreach: warmup stopped early at inflight=%u under full-duplex load\n",
								    inflight);
								break;
							}
#endif
							__atomic_store_n(&reach_write_failed, true, __ATOMIC_RELEASE);
							__atomic_store_n(&reach_stream_active, false, __ATOMIC_RELAXED);
							__atomic_store_n(&reach_streaming, false, __ATOMIC_RELEASE);
							(void)annibale_audio_amp_power(false);
#if defined(KERNEL)
							__atomic_store_n(&reach_amp_powered_stat, false, __ATOMIC_RELEASE);
#endif
							say("PCM warmup submission failed; playback stopped\n");
							thread_terminate(current_thread());
							return;
						}
						next++;
						lck_spin_lock(audio_spin_lock);
						inflight = (uint32_t)__builtin_popcount(in_flight_mask);
						slot_busy = (in_flight_mask & (1u << (next % SLOTS))) != 0;
						lck_spin_unlock(audio_spin_lock);
					}
					if (annibale_audio_amp_power(true)) {
						amp_powered = true;
#if defined(KERNEL)
						__atomic_store_n(&reach_amp_powered_stat, true, __ATOMIC_RELEASE);
#endif
						quiet_count = 0;
						/* Allow the amplifier to settle before consuming the first audio frames. */
						post_start_silence = 1;
						say("damp: smart amplifier powered on\n");
					} else {
						amp_retry_cooldown = 50;
						static uint32_t amp_startup_errors = 0;
						amp_startup_errors++;
						say("amplifier startup failed (err=%u); continuing\n", amp_startup_errors);
					}
#if defined(KERNEL)
					prev_active_loop_ns = 0;
#endif
					report_drain = true;
					lck_spin_lock(audio_spin_lock);
					backlog = ring_head - ring_tail;
					inflight = (uint32_t)__builtin_popcount(in_flight_mask);
					slot_busy = (in_flight_mask & (1u << (next % SLOTS))) != 0;
					lck_spin_unlock(audio_spin_lock);
					continue;
				}
			}

			uint32_t slot = next % SLOTS;
			bool settling = post_start_silence != 0;
			bool loud = false;
#if defined(KERNEL)
			if (retry_slot_pending) {
				settling = retry_slot_settling;
			} else
#endif
			if (settling) {
				if (reach_buffer != NULL) {
					bzero(__DEVOLATILE(void *, reach_buffer + slot * PERIOD_BYTES), PERIOD_BYTES);
				}
			} else {
				loud = fill_period_slot(slot, vol_muted);
				quiet_count = loud ? 0 : quiet_count + 1;
			}
			if (amp_retry_cooldown > 0) {
				amp_retry_cooldown--;
			}
			if (loud && !amp_powered && amp_retry_cooldown == 0) {
				if (annibale_audio_amp_power(true)) {
					amp_powered = true;
#if defined(KERNEL)
					__atomic_store_n(&reach_amp_powered_stat, true, __ATOMIC_RELEASE);
#endif
					quiet_count = 0;
					say("damp: smart amplifier powered on\n");
				} else {
					amp_retry_cooldown = 50;
					static uint32_t amp_startup_errors = 0;
					amp_startup_errors++;
					say("amplifier startup failed (err=%u); continuing\n", amp_startup_errors);
				}
#if defined(KERNEL)
				prev_active_loop_ns = 0;
#endif
			}
			__atomic_store_n(&reach_stream_active, true, __ATOMIC_RELAXED);
			if (loud || backlog > 0 || stream.playing) {
				__atomic_store_n(&reach_streaming, true, __ATOMIC_RELEASE);
			}

			bool ok = reach_sync_mode != 0 ?
			    send_audio_period(slot) : queue_audio_period_async(slot);
#if defined(KERNEL)
			if (!ok && reach_sync_mode == 0 && annibale_platform_is_waffle()) {
				/* Retry briefly on transient full-duplex GLINK intent contention without dropping PCM. */
				for (uint32_t retry = 0;
				    retry < WAFFLE_INLINE_SUBMIT_RETRIES && annibale_adsp_is_hw_up() &&
				    !__atomic_load_n(&reach_write_failed, __ATOMIC_ACQUIRE);
				    retry++) {
					delay_for_interval(2, NSEC_PER_MSEC);
					ok = queue_audio_period_async(slot);
					if (ok) {
						break;
					}
				}
			}
			if (ok) {
				submit_retries = 0;
				retry_slot_pending = false;
				retry_slot_settling = false;
			} else if (annibale_platform_is_waffle() && annibale_adsp_is_hw_up() &&
			    ++submit_retries < WAFFLE_MAX_SUBMIT_RETRIES) {
				retry_slot_pending = true;
				retry_slot_settling = settling;
				if (submit_retries == 1u) {
					say("audioreach: transient PCM submit contention (slot %u inflight %u); retrying\n",
					    slot, inflight);
				}
				break;
			}
#endif
			if (!ok) {
				__atomic_store_n(&reach_write_failed, true, __ATOMIC_RELEASE);
				__atomic_store_n(&reach_stream_active, false, __ATOMIC_RELAXED);
				__atomic_store_n(&reach_streaming, false, __ATOMIC_RELEASE);
				(void)annibale_audio_amp_power(false);
				say("PCM submission failed; playback stopped\n");
				thread_terminate(current_thread());
				return;
			}
			if (settling) {
				post_start_silence--;
			}
			report_drain = true;
			next++;

			lck_spin_lock(audio_spin_lock);
			backlog = ring_head - ring_tail;
			inflight = (uint32_t)__builtin_popcount(in_flight_mask);
			slot_busy = (in_flight_mask & (1u << (next % SLOTS))) != 0;
			lck_spin_unlock(audio_spin_lock);
			if (reach_sync_mode != 0 && backlog < PERIOD_FRAMES) {
				break;
			}
		}
		if (amp_powered && quiet_count >= QUIET_PERIODS && inflight == 0 && backlog == 0) {
			if (!annibale_audio_amp_power(false)) {
				say("amplifier powerdown failed; continuing\n");
			}
			amp_powered = false;
#if defined(KERNEL)
			__atomic_store_n(&reach_amp_powered_stat, false, __ATOMIC_RELEASE);
#endif
			__atomic_store_n(&reach_stream_active, false, __ATOMIC_RELAXED);
			__atomic_store_n(&reach_streaming, false, __ATOMIC_RELEASE);
		}

#if defined(KERNEL)
		if (annibale_platform_is_waffle() && active && (inflight >= IN_FLIGHT || slot_busy)) {
			annibale_adsp_poll_rx();
		}
#endif
		uint32_t wait_ms = active ? 5u : 25u;
#if defined(KERNEL)
		if (retry_slot_pending) {
			wait_ms = 5u;
		}
#endif
		uint64_t deadline = 0;
		clock_interval_to_deadline(wait_ms, NSEC_PER_MSEC, &deadline);
		assert_wait_deadline((event_t)__DEVOLATILE(void *, &in_flight_mask), THREAD_UNINT, deadline);

		lck_spin_lock(audio_spin_lock);
		uint32_t cur_backlog = ring_head - ring_tail;
		uint32_t cur_inflight = (uint32_t)__builtin_popcount(in_flight_mask);
		bool can_feed = cur_inflight < IN_FLIGHT &&
		    (in_flight_mask & (1u << (next % SLOTS))) == 0 &&
		    (post_start_silence != 0 || cur_backlog > 0 ||
		    (amp_powered && quiet_count < QUIET_PERIODS));
		lck_spin_unlock(audio_spin_lock);

#if defined(KERNEL)
		if (retry_slot_pending && annibale_adsp_is_hw_up()) {
			can_feed = false;
		}
#endif
		if (can_feed || __atomic_load_n(&reach_vol_wake_gen, __ATOMIC_ACQUIRE) != cur_wake ||
		    __atomic_load_n(&reach_write_failed, __ATOMIC_ACQUIRE)) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		} else {
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
}

/* Annibale Audio sink implementation */
static uint32_t
reach_audio_sink(const int16_t *frames, uint32_t count, uint64_t submission)
{
	uint32_t taken = 0;
	if (__atomic_load_n(&reach_write_failed, __ATOMIC_ACQUIRE)) {
		return 0;
	}
	if (ring_storage == NULL) {
		return 0;
	}
	uint64_t now = mach_absolute_time(), since = 0, since_chunk = 0;
	bool sound = false;

	for (uint32_t i = 0; i < count * CHANNELS; i++) {
		if (frames[i] > 8 || frames[i] < -8) {
			sound = true;
			break;
		}
	}
	lck_spin_lock(audio_spin_lock);
	/* Chunks from the same adjacent write are one paced PCM submission, not
	 * separate stream starts. Different/interleaved writes keep their own boundaries. */
	if (stream.submission != submission) {
		absolutetime_to_nanoseconds(now - stream.written_at, &since);
		absolutetime_to_nanoseconds(now - stream.last_chunk_at, &since_chunk);
		if (ring_head != ring_tail && !stream.joint &&
		    since > (uint64_t)stream.written * NSEC_PER_SEC / RATE + RESTART_MS * NSEC_PER_MSEC &&
		    since_chunk > (uint64_t)stream.last_chunk_frames * NSEC_PER_SEC / RATE + RESTART_MS * NSEC_PER_MSEC) {
			stream.joint = true;
			stream.joint_at = ring_head;
		}
		stream.submission = submission;
		stream.written_at = now;
		stream.written = 0;
	}
	/* Only successfully copied, offered frames contribute; the existing drop
	 * policy is unchanged. Saturation keeps the duration arithmetic bounded. */
	stream.written += count > UINT32_MAX - stream.written ? UINT32_MAX - stream.written : count;
	stream.last_chunk_at = now;
	stream.last_chunk_frames = count;
	while (taken < count && (ring_head - ring_tail) < RING_FRAMES) {
		uint32_t at = ring_head & RING_MASK;
		ring_storage[2 * at] = frames[2 * taken];
		ring_storage[2 * at + 1] = frames[2 * taken + 1];
		ring_head++;
		taken++;
	}
	lck_spin_unlock(audio_spin_lock);
	if (sound) {
		__atomic_store_n(&reach_sound_wake, true, __ATOMIC_RELEASE);
	}
	if (taken > 0 || sound) {
		thread_wakeup((event_t)__DEVOLATILE(void *, &in_flight_mask));
	}
	return taken;
}

/* TLMM secondary MI2S Pin Configuration (i2s1: GPIO121 SCK, GPIO122 DATA0, GPIO123 WS, GPIO124 DATA1) */
static void
configure_i2s_pins(void)
{
	vm_offset_t tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	if (tlmm == 0) {
		return;
	}
	static const struct {
		unsigned pin;
		uint32_t cfg;
	} i2s_pins[] = {
		/* ColorOS's i2s1_*_active: 4 mA each, bias off but on DATA1 (pull-down) */
		{ 121, (1u << 2) | (1u << 6) | 0u }, /* SCK: func 1, 4 mA, no-pull */
		{ 122, (1u << 2) | (1u << 6) | 0u }, /* DATA0: func 1, 4 mA, no-pull */
		{ 123, (1u << 2) | (1u << 6) | 0u }, /* WS: func 1, 4 mA, no-pull */
		{ 124, (1u << 2) | (1u << 6) | 1u }, /* DATA1: func 1, 4 mA, pull-down */
	};
	for (unsigned i = 0; i < sizeof(i2s_pins) / sizeof(i2s_pins[0]); i++) {
		vm_offset_t reg = tlmm + 0x1000UL * i2s_pins[i].pin;
		uint32_t val = *(volatile uint32_t *)reg;
		val = (val & ~(0x3ffu)) | i2s_pins[i].cfg;
		if (val & (1u << 11)) {
			val |= (1u << 12); /* Hand to AP */
		}
		*(volatile uint32_t *)reg = val;
		__builtin_arm_dsb(0xf);
	}
	say("I2S1 TLMM pins GPIO121-124 configured for secondary MI2S (func 1)\n");
}

void
annibale_audio_reach_init(void)
{
	uint32_t speaker = 1;

	/* The feeder powers the amplifiers for calibration before iOS submits PCM. */
	(void)PE_parse_boot_argn("annibale_speaker", &speaker, sizeof(speaker));
	if (speaker == 0) {
		say("built-in speaker disabled by annibale_speaker=0\n");
		return;
	}

	say("initializing ADSP AudioReach & LPASS subsystem...\n");

	if (audio_lock_grp == NULL) {
		audio_lock_grp = lck_grp_alloc_init("reach-audio", LCK_GRP_ATTR_NULL);
		audio_spin_lock = lck_spin_alloc_init(audio_lock_grp, LCK_ATTR_NULL);
		cmd_oob_lock = lck_mtx_alloc_init(audio_lock_grp, LCK_ATTR_NULL);
	}

	/* 1. Start or attach to SM8750 LPASS ADSP */
	annibale_adsp_init();

	/* 2. Configure LPASS SMMU streams 0x1001, 0x1081, 0x1061 for stage-1 bypass */
	(void)smmu_configure_bypass(AUDIO_STREAM);
	(void)smmu_configure_bypass(AUDIO_STREAM_ALT1);
	(void)smmu_configure_bypass(AUDIO_STREAM_ALT2);

	/* 3. Locate 64 KiB DMA buffer in lowdma [0xcf66f000, 0xcf67f000) */
	uint64_t low = 0, mb = 0;
	if (PE_parse_boot_argn("lowdma", &low, sizeof(low)) && low != 0) {
		if (!PE_parse_boot_argn("lowdma_mb", &mb, sizeof(mb)) || mb == 0) {
			mb = 128;
		}
		uint64_t low_end = low + (mb << 20);
		if (LOWDMA_AUDIO_PA >= low && LOWDMA_AUDIO_PA + BUFFER_BYTES <= low_end) {
			buffer_pa = LOWDMA_AUDIO_PA;
		} else if (low_end <= 0x100000000ULL) {
			buffer_pa = low + ((mb - 1) << 20);
		} else {
			buffer_pa = low + 0x766f000ULL;
		}
	} else if (annibale_platform_is_waffle()) {
		say("lowdma boot-arg missing on waffle; refusing unowned fallback PA %#llx\n", LOWDMA_AUDIO_PA);
		return;
	} else {
		buffer_pa = LOWDMA_AUDIO_PA;
	}
	/* Low 4 bits of stream 0x1001 go into bits 35:32 of DSP address on SM8750 LPASS SMMU */
	dsp_address = buffer_pa | ((uint64_t)(AUDIO_STREAM & 0x0fu) << 32);
	reach_buffer = (volatile uint8_t *)ml_io_map_wcomb(buffer_pa, BUFFER_BYTES);
	if (reach_buffer == NULL) {
		say("failed to map low DMA buffer at %#llx\n", buffer_pa);
		return;
	}
	bzero(__DEVOLATILE(void *, reach_buffer), BUFFER_BYTES);
	say("64 KiB contiguous DMA buffer ready at PA %#llx (DSP %#llx)\n", buffer_pa, dsp_address);

	/* 4. Allocate local PCM ring and configure speaker protection */
	if (ring_storage == NULL) {
		ring_storage = kalloc_data(RING_FRAMES * CHANNELS * sizeof(int16_t), Z_WAITOK | Z_ZERO);
	}
	if (ring_storage == NULL) {
		__atomic_store_n(&reach_write_failed, true, __ATOMIC_RELEASE);
		say("AudioReach PCM ring unavailable; playback sink not published\n");
		return;
	}
	/* No gain before the guard: the TFA986x amplifiers keep the vendor profile's gain, so full
	 * scale is already the amplifiers' loudest. iOS's volume arrives as attenuation (its 50% is
	 * 23 dB under the top); the 12 dB boost this had put 50% at 11 dB under full scale and left
	 * the top of the range to the limiters. */
	annibale_guard_configure(true, 0);
	annibale_guard_attenuation(18 * 8);

	/* 5. Configure secondary MI2S TLMM pins */
	configure_i2s_pins();

	/* 6. Probe Smart Amplifiers on I2C */
	(void)annibale_audio_amp_probe();

	/* 7. Register GPR completion handler before launching the feeder */
	(void)PE_parse_boot_argn("reach_sync", &reach_sync_mode, sizeof(reach_sync_mode));
#if defined(KERNEL)
	{
		uint32_t extra_db = annibale_platform_is_waffle() ? 6u : 3u;
		reach_extra_db = extra_db;
		if (PE_parse_boot_argn("reach_extra_db", &extra_db, sizeof(extra_db))) {
			reach_extra_db = extra_db <= 36u ? extra_db : 36u;
		}
		if (annibale_platform_is_waffle() || reach_extra_db != 3u) {
			say("audioreach: reach_extra_db=%u dB extra headroom\n", reach_extra_db);
		}
	}
#endif
	annibale_adsp_set_gpr_event(reach_gpr_event);

	/* 8. Launch feeder thread (BASEPRI_PREEMPT=92 on waffle to prevent audio starvation) */
	thread_t th;
#if defined(KERNEL)
	kern_return_t kr = annibale_platform_is_waffle() ?
	    kernel_thread_start_priority(reach_feeder_thread, NULL, 92, &th) :
	    kernel_thread_start(reach_feeder_thread, NULL, &th);
#else
	int kr = kernel_thread_start(reach_feeder_thread, NULL, &th);
#endif
	if (kr != KERN_SUCCESS) {
		__atomic_store_n(&reach_write_failed, true, __ATOMIC_RELEASE);
		say("AudioReach feeder launch failed (%d); playback sink not published\n", kr);
		return;
	}
	thread_set_thread_name(th, "reach-audio-feeder");
	thread_deallocate(th);
	/* The feeder can still fail during asynchronous graph setup. The sink
	 * then rejects frames via reach_write_failed instead of pretending to
	 * take them. Do not expose a ring without an actual feeder thread. */
	annibale_audio_set_sink("annibale-reach", reach_audio_sink);
	say("ADSP AudioReach feeder launched; playback sink published\n");
}

#if defined(KERNEL)
SYSCTL_DECL(_kern_annibale);

static int
audio_reach_status_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	char text[192];
	uint32_t mask = __atomic_load_n(&in_flight_mask, __ATOMIC_ACQUIRE);
	int n = snprintf(text, sizeof(text),
	    "graphs=%u write_failed=%u active=%u amp=%u sent=%u done=%u inflight=%u recoveries=%u",
	    __atomic_load_n(&reach_graphs_up, __ATOMIC_ACQUIRE) ? 1u : 0u,
	    __atomic_load_n(&reach_write_failed, __ATOMIC_ACQUIRE) ? 1u : 0u,
	    __atomic_load_n(&reach_stream_active, __ATOMIC_ACQUIRE) ? 1u : 0u,
	    __atomic_load_n(&reach_amp_powered_stat, __ATOMIC_ACQUIRE) ? 1u : 0u,
	    __atomic_load_n(&reach_sent_count, __ATOMIC_ACQUIRE),
	    __atomic_load_n(&reach_done_count, __ATOMIC_ACQUIRE),
	    (uint32_t)__builtin_popcount(mask),
	    __atomic_load_n(&reach_recovery_count, __ATOMIC_ACQUIRE));
	return SYSCTL_OUT(req, text, MIN((size_t)n + 1u, sizeof(text)));
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, audio_reach_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, audio_reach_status_sysctl, "A", "AudioReach playback status");
#endif
