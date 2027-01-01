/*
 * SM8750 (annibale) LPASS ADSP loader, RPMh rail/regulator voter, and GLINK/GPR transport.
 *
 * Hardware map (SM8750 / REDMI K90):
 *   - SMEM:        0x81d00000 (size 0x00200000), remote PID 2 (SMEM_ADSP)
 *                  SMP2P items: 443 (theirs, "slave-kernel"), 429 (ours, "master-kernel")
 *                  Crash reason: 423
 *                  GLINK items: 478 (descriptor), 479 (tx queue), 480 (rx queue)
 *   - CMD DB:      0x81c60000 (size 0x00020000)
 *   - Apps RSC:    0x16520000 (DRV 2, v3 TCS layout)
 *   - AOSS QMP:    0x0c300000 (size 0x00000400)
 *   - IPCC:        0x00406000 (client 3 = LPASS, signal 0 = GLINK, signal 2 = SMP2P)
 *   - ADSP DTB:    0x9ed80000 (size 0x00080000), PAS ID 0x24 (adsp_dtb.mdt + .b00..b02)
 *   - ADSP Image:  0x9ee00000 (size 0x04580000), PAS ID 1 (adsp.mdt + .b00..b56)
 */

#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/annibale_ipcc.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/annibale_audio.h>
#include <sys/annibale_input.h>
#include <sys/annibale_rpmh.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
extern uint64_t kvtophys(vm_offset_t va);
extern kern_return_t thread_terminate(thread_t thread);
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter,
    integer_t priority, thread_t *new_thread);
extern const uint8_t *annibale_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern bool annibale_ufs_fat16_fw_read(const char *name, uint64_t *size_out, volatile void *dst_buf, uint64_t dst_cap);
extern bool annibale_ufs_fat16_path_read(const char *path, uint64_t *size_out, volatile void *dst_buf, uint64_t dst_cap);

static LCK_GRP_DECLARE(annibale_ipc_lock_group, "annibale-ipc");
LCK_MTX_DECLARE(annibale_aop_mailbox_lock, &annibale_ipc_lock_group);
LCK_MTX_DECLARE(annibale_smem_alloc_lock, &annibale_ipc_lock_group);

#define say(...) printf("aadsp: " __VA_ARGS__)

/* ---- Hardware addresses & constants ---------------------------------------------------------- */

#define SMEM_PHYS                 0x81d00000UL
#define SMEM_SIZE                 0x00200000u
#define SMEM_US                   0u
#define SMEM_ADSP                 2u
#define SMEM_GLOBAL               0xfffeu
#define SMEM_CANARY               0xa5a5u
#define ITEM_SMP2P_OURS           429u
#define ITEM_SMP2P_THEIRS         443u
#define ITEM_CRASH_REASON         423u
#define ITEM_GLINK_DESC           478u
#define ITEM_GLINK_OUR_Q          479u
#define ITEM_GLINK_THEIR_Q        480u
#define SMP2P_MAGIC               0x504d5324u
#define SMP2P_VERSION             1u
#define SMP2P_SSR_ACK             (1u << 0)
#define SSR_ACK                   (1u << 0)
#define DSP_READY                 (1u << 1)
#define DSP_HANDOVER              (1u << 2)
#define AOSS_PHYS                 0x0c300000UL
#define AOSS_SIZE                 0x00000400UL
#define QMP_MAGIC_VALUE           0x4d41494cu
#define QMP_THEIR_CHANNEL         0x14u
#define QMP_THEIR_CHANNEL_ACK     0x18u
#define QMP_OUR_LINK              0x24u
#define QMP_OUR_LINK_ACK          0x28u
#define QMP_OUR_CHANNEL           0x2cu
#define QMP_OUR_CHANNEL_ACK       0x30u
#define QMP_OUR_BOX_SIZE          0x34u
#define QMP_OUR_BOX               0x38u
#define QMP_UP                    0x0000ffffu
#define QMP_MESSAGE               64u
#define IPCC_PHYS                 0x00406000UL
#define IPCC_SIZE                 0x00001000UL
#define IPCC_SEND                 0x0cu
#define IPCC_CLIENT_AOP           0u
#define IPCC_CLIENT_LPASS         3u
#define IPCC_SIGNAL_GLINK         0u
#define IPCC_SIGNAL_SMP2P         2u
/* waffle (OnePlus 12, SM8650): its reserved-memory q6_adsp_dtb_region@9de80000 and adspslpi_region@9df00000 */
#define ADSP_DTB_MEMORY           (annibale_platform_is_waffle() ? 0x9de80000u : 0x9ed80000u)
#define ADSP_DTB_MEMORY_SIZE      0x00080000u
#define PAS_ADSP_DTB              0x24u
#define ADSP_MEMORY               (annibale_platform_is_waffle() ? 0x9df00000u : 0x9ee00000u)
#define ADSP_MEMORY_SIZE          (annibale_platform_is_waffle() ? 0x05280000u : 0x04580000u)
#define PAS_ADSP                  1u
#define SCM_PAS_INIT_IMAGE        0x42000201UL
#define SCM_PAS_MEM_SETUP         0x42000202UL
#define SCM_PAS_AUTH_AND_RESET    0x42000205UL
#define SCM_PAS_SHUTDOWN          0x42000206UL
#define MDT_HASH(flags)           ((((flags) >> 24) & 7u) == 2u)
#define MDT_RELOCATABLE(flags)    (((flags) & (1u << 27)) != 0)
#define MAX_SEGMENTS              64u
#define GLINK_QUEUE_SIZE          0x4000u
#define GLINK_VERSION             0u
#define GLINK_VERSION_ACK         1u
#define GLINK_OPEN                2u
#define GLINK_CLOSE               3u
#define GLINK_OPEN_ACK            4u
#define GLINK_INTENT              5u
#define GLINK_RX_DONE             6u
#define GLINK_RX_INTENT_REQ       7u
#define GLINK_RX_INTENT_REQ_ACK   8u
#define GLINK_TX_DATA             9u
#define GLINK_CLOSE_ACK           11u
#define GLINK_TX_DATA_CONT        12u
#define GLINK_DONE_REUSE          14u
#define APM_CMD_GET_SPF_STATE     0x01001021u
#define APM_CMD_RSP_GET_SPF_STATE 0x02001007u
#define GPR_BASIC_RSP_RESULT      0x02001005u
#define OP_MEM_MAP                0x0100100cu
#define OP_MEM_MAP_DONE           0x02001001u
#define OP_WRITE                  0x0400100au
#define OP_WRITE_DONE             0x05001004u
#define OP_READ_BUF               0x0400100bu
#define OP_READ_BUF_DONE          0x05001005u
#define PRM_CMD_REQUEST_HW_RSC    0x0100100fu
#define PRM_CMD_RSP_REQUEST_HW_RSC 0x02001002u

struct smem_table_entry {
	uint32_t offset, size, flags;
	uint16_t host0, host1;
	uint32_t cacheline, reserved[7];
};

struct smem_table {
	uint8_t  magic[4];
	uint32_t version, count, reserved[5];
};

struct smem_partition {
	uint8_t  magic[4];
	uint16_t host0, host1;
	uint32_t size, free_uncached, free_cached, reserved[3];
};

struct smem_entry {
	uint16_t canary, item;
	uint32_t size;
	uint16_t padding_data, padding_header;
	uint32_t reserved;
};

struct smp2p_item {
	uint32_t magic, version;
	uint16_t local, remote, total, valid;
	uint32_t flags;
	struct { char name[16]; uint32_t value; } entry[16];
};

struct elf_segment {
	uint32_t type, offset, vaddr, paddr, file_size, memory_size, flags, align;
};

struct fw_image {
	const uint8_t *header;
	uint64_t       header_size;
	bool           from_root;
	struct {
		uint32_t       at, file_size, memory_size, seg_idx;
		const uint8_t *file;
		bool           from_root;
	} segment[MAX_SEGMENTS];
	unsigned       segments;
	uint32_t       size;
};

typedef bool (*annibale_gpr_event_fn)(uint32_t src_port, uint32_t dst_port, uint32_t opcode,
    uint32_t token, const void *payload, uint32_t len);

void annibale_adsp_init(void);
bool annibale_adsp_ready(void);
bool annibale_adsp_is_hw_up(void);
bool annibale_adsp_gpr_send(const void *pkt, uint32_t len, uint32_t wait_ms,
    uint32_t *rsp_opcode, uint32_t *rsp_words, uint32_t max_words);
void annibale_adsp_set_gpr_event(annibale_gpr_event_fn handler);
void annibale_adsp_poll_rx(void);
extern bool annibale_audio_reach_is_active(void);
extern bool annibale_audio_reach_is_streaming(void);
extern void annibale_pmic_glink_set_tx(int (*tx_fn)(const void *data, uint32_t len));
extern void annibale_pmic_glink_rx(const void *data, uint32_t len);

/* ---- State ----------------------------------------------------------------------------------- */

static LCK_GRP_DECLARE(aadsp_lck_grp, "annibale-adsp");
static LCK_MTX_DECLARE(aadsp_lock, &aadsp_lck_grp);
static LCK_MTX_DECLARE(aadsp_gpr_lock, &aadsp_lck_grp);
static LCK_MTX_DECLARE(aadsp_tx_lock, &aadsp_lck_grp);
static LCK_MTX_DECLARE(glink_tx_lock, &aadsp_lck_grp);
static LCK_MTX_DECLARE(glink_rx_lock, &aadsp_lck_grp);
static LCK_MTX_DECLARE(glink_intent_lock, &aadsp_lck_grp);
/* RX may acquire the intent, GPR and GLINK TX locks. Release those locks before
 * polling RX. Receive callbacks run under glink_rx_lock and must not send or poll. */

static volatile uint8_t *smem_base;
static vm_offset_t aoss_base, ipcc_base;
static uint32_t aoss_our_box;

static bool adsp_inited, smem_mapped_at_init, adsp_hw_up;
static volatile bool adsp_stopped;       /* annibale_adsp_stop(): the OnePlus 12's ADSP shut down for the return */
/*
 * FastRPC with the ADSP: always on the K90; on the OnePlus 12 (waffle) only with waffle_sensors=1, whose
 * sensors PD (the SSC's registry and its files, annibale_adsp_apps_std.inc) needs it. Off, as before,
 * the OnePlus 12's ADSP gets GLINK and IPCRTR only.
 */
static bool adsp_fastrpc_wanted = true;
static uint16_t glink_gpr_our_cid, glink_gpr_their_cid;
static uint16_t glink_pmic_our_cid, glink_pmic_their_cid;
struct glink_remote_intent {
	struct glink_remote_intent *next;
	uint32_t id, size;
	bool free;
};
struct glink_intent_pool {
	struct glink_remote_intent *head;
};
static struct glink_intent_pool glink_gpr_intents, glink_pmic_intents;
static uint32_t glink_our_read_at, glink_our_write_at, glink_their_read_at, glink_their_write_at;
static uint32_t glink_our_q, glink_their_q, glink_our_q_size, glink_their_q_size, glink_tx_write_pos;
static uint64_t glink_last_rx_us;
static uint32_t smp2p_our_val;
static volatile uint32_t adsp_glink_invalid_rx, adsp_glink_tx_full;
static volatile uint32_t adsp_ipcrtr_rx_pkts, adsp_gpr_rx_pkts, adsp_last_smp2p_val;

static annibale_gpr_event_fn gpr_event_handler;
static uint32_t waited_token, waited_opcode, waited_words[32], waited_word_count;
static uint32_t waited_response_src, waited_response_dst;
static bool waited_done;

/* ---- Low-level MMIO & timing helpers --------------------------------------------------------- */

static inline uint32_t mmio_rd(vm_offset_t addr)
{
	uint32_t v = *(volatile uint32_t *)addr;
	__builtin_arm_dsb(0xf);
	return v;
}

static inline void mmio_wr(vm_offset_t addr, uint32_t val)
{
	__builtin_arm_dsb(0xf);
	*(volatile uint32_t *)addr = val;
	__builtin_arm_dsb(0xf);
}

static uint64_t now_us(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000ULL;
}

static inline void sleep_us(uint32_t us) { delay_for_interval(us, NSEC_PER_USEC); }
static inline void sleep_ms(uint32_t ms) { delay_for_interval(ms, NSEC_PER_MSEC); }

static void ipcc_ring(uint32_t client, uint32_t signal)
{
	if (ipcc_base == 0) {
		ipcc_base = ml_io_map(IPCC_PHYS, IPCC_SIZE);
	}
	if (ipcc_base != 0) {
		mmio_wr(ipcc_base + IPCC_SEND, (client << 16) | signal);
	}
}

/* ---- SMEM access & lookup -------------------------------------------------------------------- */
static bool smem_ensure(void)
{
	if (smem_base == NULL) {
		smem_base = (volatile uint8_t *)ml_io_map_unmappable(SMEM_PHYS, SMEM_SIZE, VM_WIMG_WCOMB);
	}
	return smem_base != NULL;
}

static bool smem_peek(uint32_t offset, void *to, uint32_t size)
{
	if (!smem_ensure() || (uint64_t)offset + (uint64_t)size > SMEM_SIZE) {
		return false;
	}
	for (uint32_t i = 0; i < size; i++) {
		((uint8_t *)to)[i] = smem_base[offset + i];
	}
	return true;
}

static void smem_poke(uint32_t offset, uint32_t val)
{
	if (smem_ensure() && (uint64_t)offset + 4ULL <= SMEM_SIZE) {
		mmio_wr((vm_offset_t)(smem_base + offset), val);
	}
}

static uint32_t smem_partition_find(uint16_t host0, uint16_t host1, uint32_t *part_size, uint32_t *cacheline)
{
	struct smem_table table;
	struct smem_table_entry entry;
	struct smem_partition part;
	uint32_t toc_off = SMEM_SIZE - 0x1000u;

	if (!smem_peek(toc_off, &table, sizeof(table)) || memcmp(table.magic, "$TOC", 4) != 0) {
		toc_off = 0;
		if (!smem_peek(toc_off, &table, sizeof(table)) || memcmp(table.magic, "$TOC", 4) != 0) {
			return 0;
		}
	}
	for (uint32_t i = 0; i < table.count && i < 64; i++) {
		if (!smem_peek(toc_off + sizeof(table) + i * sizeof(entry), &entry, sizeof(entry))) {
			return 0;
		}
		if (entry.offset == 0 || entry.size == 0 || entry.offset + entry.size > SMEM_SIZE) {
			continue;
		}
		if (!((entry.host0 == host0 && entry.host1 == host1) ||
		      (entry.host0 == host1 && entry.host1 == host0))) {
			continue;
		}
		if (!smem_peek(entry.offset, &part, sizeof(part)) || memcmp(part.magic, "$PRT", 4) != 0) {
			return 0;
		}
		if (part_size != NULL) *part_size = part.size;
		if (cacheline != NULL) *cacheline = entry.cacheline;
		return entry.offset;
	}
	return 0;
}

static uint32_t smem_item_in_partition(uint16_t host0, uint16_t host1, uint32_t wanted, uint32_t *size_out)
{
	uint32_t part_off, part_size = 0, cacheline = 0;
	struct smem_partition part;
	struct smem_entry e;

	part_off = smem_partition_find(host0, host1, &part_size, &cacheline);
	if (part_off == 0 || !smem_peek(part_off, &part, sizeof(part)) ||
	    part.free_uncached > part_size || part.free_cached > part_size ||
	    part.free_uncached > part.free_cached ||
	    (uint64_t)part_off + (uint64_t)part_size > SMEM_SIZE) {
		return 0;
	}
	for (uint32_t at = sizeof(part); (uint64_t)at + sizeof(e) <= (uint64_t)part.free_uncached; ) {
		if (!smem_peek(part_off + at, &e, sizeof(e)) || e.canary != SMEM_CANARY) {
			break;
		}
		if (e.padding_data > e.size || (uint64_t)e.size > (uint64_t)part_size) {
			break;
		}
		uint64_t data = (uint64_t)part_off + (uint64_t)at + sizeof(e) + (uint64_t)e.padding_header;
		if (data < (uint64_t)part_off ||
		    data + (uint64_t)e.size > (uint64_t)part_off + (uint64_t)part.free_uncached ||
		    data + (uint64_t)e.size > SMEM_SIZE) {
			break;
		}
		if (e.item == wanted) {
			if (size_out != NULL) *size_out = e.size - e.padding_data;
			return (uint32_t)data;
		}
		uint64_t step = sizeof(e) + (uint64_t)e.padding_header + (uint64_t)e.size;
		if ((uint64_t)at + step > (uint64_t)part.free_uncached) {
			break;
		}
		at = (uint32_t)((uint64_t)at + step);
	}
	if (cacheline != 0 && (uint64_t)cacheline <= (uint64_t)part_size) {
		for (uint32_t at = part_size - cacheline;
		    (uint64_t)at >= (uint64_t)part.free_cached && (uint64_t)at < (uint64_t)part_size; ) {
			if (!smem_peek(part_off + at, &e, sizeof(e)) || e.canary != SMEM_CANARY) {
				break;
			}
			if (e.padding_data > e.size || (uint64_t)e.size > (uint64_t)at - (uint64_t)part.free_cached) {
				break;
			}
			uint64_t sub_offset = (uint64_t)e.padding_header + (uint64_t)e.size;
			if ((uint64_t)at < sub_offset) {
				break;
			}
			uint64_t data = (uint64_t)part_off + ((uint64_t)at - sub_offset);
			if (data < (uint64_t)part_off + (uint64_t)part.free_cached ||
			    data + (uint64_t)e.size > (uint64_t)part_off + (uint64_t)part_size ||
			    data + (uint64_t)e.size > SMEM_SIZE) {
				break;
			}
			if (e.item == wanted) {
				if (size_out != NULL) *size_out = e.size - e.padding_data;
				return (uint32_t)data;
			}
			uint64_t decr = sub_offset + (uint64_t)cacheline;
			if ((uint64_t)at < decr) {
				break;
			}
			at = (uint32_t)((uint64_t)at - decr);
		}
	}
	return 0;
}

#include "annibale_apss_sleep_stats.inc"
static uint32_t smem_item(uint32_t wanted, uint32_t *size_out)
{
	uint32_t at = smem_item_in_partition(SMEM_US, SMEM_ADSP, wanted, size_out);
	return at != 0 ? at : smem_item_in_partition(SMEM_GLOBAL, SMEM_GLOBAL, wanted, size_out);
}

/*
 * waffle (OnePlus 12): the DDR details the boot firmware leaves in SMEM item 603, read only, for the
 * highest bank bit the A750's UBWC setup needs (adreno8_gpu.c, gpu_hbb=). The layouts are Linux's
 * (soc: qcom: smem: Expose DDR data from SMEM, v3, 2026-01): no version field, natural alignment,
 * the version told by the item's size; v4 keeps the bit per channel and rank, v5 to v7 in the
 * regions block. Nothing is written and nothing is applied: the log says what is there.
 */
struct waffle_ddr_part { uint16_t rev1, rev2, width, density; };
struct waffle_ddr_freq { uint32_t khz; uint8_t enabled; };
struct waffle_ddr_plan_v3 { struct waffle_ddr_freq freq[13]; uint8_t count; uint64_t clk_period; };
struct waffle_ddr_plan_v5 { struct waffle_ddr_freq freq[14]; uint8_t count; uint64_t clk_period; uint32_t max_nom; };
struct waffle_ddr_v4 {
	uint8_t manufacturer, type;
	struct waffle_ddr_part part[8];
	struct waffle_ddr_plan_v3 plan;
	uint8_t channels, ranks[8], hbb[8][2];
};
struct waffle_ddr_regions_v5 {
	uint32_t count;
	uint64_t rank0_size, rank1_size, cs0_start, cs1_start;
	uint32_t hbb;
};
struct waffle_ddr_region_v5 {
	uint64_t start, size, controller;
	uint32_t granule_mb;
	uint8_t rank, segment_index;
	uint64_t segment_offset;
};
struct waffle_ddr_v5 {
	uint8_t manufacturer, type;
	struct waffle_ddr_part part[8];
	struct waffle_ddr_plan_v5 plan;
	uint8_t channels, sct_or_pad;
	struct waffle_ddr_regions_v5 regions;
};

void
annibale_waffle_ddr_report(void)
{
	uint32_t size = 0, at = smem_item(603, &size);
	uint8_t raw[1024] = { 0 };
	uint32_t n = size < sizeof(raw) ? size : (uint32_t)sizeof(raw);

	if (at == 0 || size == 0) {
		printf("waffle: ddr: no SMEM item 603\n");
		return;
	}
	if (!smem_peek(at, raw, n)) {
		printf("waffle: ddr: SMEM item 603 (%u B) not readable\n", size);
		return;
	}
	printf("waffle: ddr: SMEM item 603: %u B, manufacturer %#x, type %u (v4 is %u B; v5 is %u B and %u per region)\n",
	    size, raw[0], raw[1], (unsigned)sizeof(struct waffle_ddr_v4), (unsigned)sizeof(struct waffle_ddr_v5),
	    (unsigned)sizeof(struct waffle_ddr_region_v5));
	if (n >= sizeof(struct waffle_ddr_v5)) {
		const struct waffle_ddr_v5 *v5 = (const struct waffle_ddr_v5 *)(const void *)raw;
		printf("waffle: ddr: as v5..v7: %u channels, %u regions, rank sizes %#llx %#llx, highest bank bit %u\n",
		    v5->channels, v5->regions.count, v5->regions.rank0_size, v5->regions.rank1_size, v5->regions.hbb);
	}
	if (n >= sizeof(struct waffle_ddr_v4)) {
		const struct waffle_ddr_v4 *v4 = (const struct waffle_ddr_v4 *)(const void *)raw;
		printf("waffle: ddr: as v4: %u channels, ranks %u %u, highest bank bit (ch0 rank0) %u, (ch0 rank1) %u\n",
		    v4->channels, v4->ranks[0], v4->ranks[1], v4->hbb[0][0], v4->hbb[0][1]);
	}
	for (uint32_t i = 0; i < n; i += 32) {
		char line[3 * 32 + 1];
		uint32_t k, pos = 0;
		for (k = 0; k < 32 && i + k < n; k++) {
			pos += (uint32_t)snprintf(line + pos, sizeof(line) - pos, "%02x ", raw[i + k]);
		}
		printf("waffle: ddr: %03x: %s\n", i, line);
	}
}

static uint32_t smem_alloc_item(uint32_t item, uint32_t size)
{
	uint32_t existing_sz = 0, at = smem_item(item, &existing_sz);
	if (at != 0) {
		return existing_sz >= size ? at : 0;
	}
	uint32_t part_off = smem_partition_find(SMEM_US, SMEM_ADSP, NULL, NULL);
	struct smem_partition part;
	uint32_t padded = (size + 7u) & ~7u;

	if (part_off == 0 || !smem_peek(part_off, &part, sizeof(part)) ||
	    part.free_uncached + sizeof(struct smem_entry) + padded > part.free_cached) {
		return 0;
	}
	uint32_t hdr = part_off + part.free_uncached;
	uint32_t data = hdr + (uint32_t)sizeof(struct smem_entry);
	for (uint32_t i = 0; i < padded; i += 4) {
		smem_poke(data + i, 0);
	}
	smem_poke(hdr + 0, SMEM_CANARY | (item << 16));
	smem_poke(hdr + 4, padded);
	smem_poke(hdr + 8, (uint16_t)(padded - size));
	smem_poke(hdr + 12, 0);
	__builtin_arm_dmb(0xf);
	smem_poke(part_off + 12, part.free_uncached + (uint32_t)sizeof(struct smem_entry) + padded);
	return data;
}

/* ---- RPMh ARC Rail Voter (shared annibale_rpmh helper) --------------------------------------- */

static bool vote_adsp_rails(uint32_t level)
{
	return annibale_rpmh_arc_vote("lcx.lvl", level) &&
	    annibale_rpmh_arc_vote("lmx.lvl", level);
}

/* ---- AOSS QMP Mailbox ------------------------------------------------------------------------ */

bool
annibale_aoss_send_msg(const char *msg)
{
	uint32_t words[QMP_MESSAGE / 4] = { 0 };
	bool ok = false;

	lck_mtx_lock(&annibale_aop_mailbox_lock);
	if (aoss_base == 0) {
		aoss_base = ml_io_map(AOSS_PHYS, AOSS_SIZE);
		if (aoss_base == 0) {
			lck_mtx_unlock(&annibale_aop_mailbox_lock);
			return false;
		}
	}
	if (aoss_our_box == 0) {
		if (mmio_rd(aoss_base) != QMP_MAGIC_VALUE) {
			lck_mtx_unlock(&annibale_aop_mailbox_lock);
			return false;
		}
		mmio_wr(aoss_base + QMP_OUR_LINK, QMP_UP);
		ipcc_ring(IPCC_CLIENT_AOP, 0);
		for (unsigned i = 0; i < 200 && mmio_rd(aoss_base + QMP_OUR_LINK_ACK) != QMP_UP; i++) sleep_ms(1);
		mmio_wr(aoss_base + QMP_OUR_CHANNEL, QMP_UP);
		if (mmio_rd(aoss_base + QMP_THEIR_CHANNEL) == QMP_UP) {
			mmio_wr(aoss_base + QMP_THEIR_CHANNEL_ACK, QMP_UP);
		}
		ipcc_ring(IPCC_CLIENT_AOP, 0);
		for (unsigned i = 0; i < 200 && mmio_rd(aoss_base + QMP_OUR_CHANNEL_ACK) != QMP_UP; i++) sleep_ms(1);
		uint32_t box = mmio_rd(aoss_base + QMP_OUR_BOX), bsz = mmio_rd(aoss_base + QMP_OUR_BOX_SIZE);
		if (box >= AOSS_SIZE || bsz < QMP_MESSAGE) {
			lck_mtx_unlock(&annibale_aop_mailbox_lock);
			return false;
		}
		aoss_our_box = box;
	}
	if (mmio_rd(aoss_base + aoss_our_box) != 0) {
		lck_mtx_unlock(&annibale_aop_mailbox_lock);
		return false;
	}
	strlcpy((char *)words, msg, sizeof(words));
	for (unsigned i = 0; i < QMP_MESSAGE / 4; i++) {
		mmio_wr(aoss_base + aoss_our_box + 4 + 4 * i, words[i]);
	}
	mmio_wr(aoss_base + aoss_our_box, QMP_MESSAGE);
	ipcc_ring(IPCC_CLIENT_AOP, 0);
	for (unsigned i = 0; i < 500; i++) {
		if (mmio_rd(aoss_base + aoss_our_box) == 0) {
			ok = true;
			break;
		}
		sleep_ms(2);
	}
	if (!ok) mmio_wr(aoss_base + aoss_our_box, 0);
	lck_mtx_unlock(&annibale_aop_mailbox_lock);
	return ok;
}

#include "annibale_adsp_fw.inc"

/* ---- GLINK & GPR Transport ------------------------------------------------------------------- */

static uint32_t glink_q_read32(uint32_t q_off, uint32_t q_sz, uint32_t at)
{
	uint32_t v = 0;
	smem_peek(q_off + (at % q_sz), &v, 4);
	return v;
}

static bool glink_q_write(uint32_t q_off, uint32_t q_sz, uint32_t *write_at, const void *buf, uint32_t len)
{
	const uint8_t *bytes = (const uint8_t *)buf;
	uint32_t aligned = (len + 7u) & ~7u;
	if (q_sz < 8 || aligned >= q_sz - 8) return false;
	lck_mtx_lock(&glink_tx_lock);
	uint32_t pos = *write_at;
	if (pos >= q_sz) {
		lck_mtx_unlock(&glink_tx_lock);
		return false;
	}
	if (q_off == glink_our_q && glink_our_read_at != 0 && q_sz > aligned + 8u) {
		for (unsigned wait = 0; wait < 200; wait++) {
			uint32_t r = 0;
			smem_peek(glink_our_read_at, &r, 4);
			uint32_t used = (pos >= r) ? (pos - r) : (q_sz - r + pos);
			if (used + aligned + 8u < q_sz) {
				break;
			}
			if (wait == 100) {
				ipcc_ring(IPCC_CLIENT_LPASS, IPCC_SIGNAL_GLINK);
			}
			if (wait == 199) {
				uint32_t fc = __atomic_add_fetch(&adsp_glink_tx_full, 1u, __ATOMIC_RELAXED);
				if (fc <= 16u) {
					say("glink tx queue full: r=%u pos=%u aligned=%u q_sz=%u\n", r, pos, aligned, q_sz);
				}
				lck_mtx_unlock(&glink_tx_lock);
				return false;
			}
			sleep_us(100);
		}
	}
	for (uint32_t i = 0; i < aligned; i += 4) {
		uint32_t w = 0;
		for (uint32_t b = 0; b < 4 && (i + b) < len; b++) {
			w |= (uint32_t)bytes[i + b] << (8 * b);
		}
		smem_poke(q_off + (pos % q_sz), w);
		pos = (pos + 4) % q_sz;
	}
	__builtin_arm_dmb(0xf);
	*write_at = pos;
	smem_poke(glink_our_write_at, pos);
	ipcc_ring(IPCC_CLIENT_LPASS, IPCC_SIGNAL_GLINK);
	lck_mtx_unlock(&glink_tx_lock);
	return true;
}

static void glink_send_cmd2(uint16_t cmd, uint16_t p1, uint32_t p2)
{
	uint32_t words[2] = { cmd | ((uint32_t)p1 << 16), p2 };
	glink_q_write(glink_our_q, glink_our_q_size, &glink_tx_write_pos, words, sizeof(words));
}

static void glink_send_open(uint16_t cid, const char *name)
{
	uint8_t pkt[32] = { 0 };
	uint16_t nlen = (uint16_t)(strlen(name) + 1), cmd = GLINK_OPEN;
	memcpy(pkt + 0, &cmd, 2);
	memcpy(pkt + 2, &cid, 2);
	memcpy(pkt + 4, &nlen, 2);
	memcpy(pkt + 8, name, nlen);
	glink_q_write(glink_our_q, glink_our_q_size, &glink_tx_write_pos, pkt, 8u + nlen);
}

static void glink_queue_intents(uint16_t cid)
{
	for (uint32_t id = 1; id <= 8; id++) {
		uint32_t pkt[4] = { GLINK_INTENT | ((uint32_t)cid << 16), 1u, 2048u, id };
		glink_q_write(glink_our_q, glink_our_q_size, &glink_tx_write_pos, pkt, sizeof(pkt));
	}
}

static void handle_incoming_gpr(const uint8_t *data, uint32_t len)
{
	__atomic_add_fetch(&adsp_gpr_rx_pkts, 1u, __ATOMIC_RELAXED);
	if (len < 24) {
		return;
	}
	uint32_t src_port, dst_port, token, opcode;
	memcpy(&src_port, data + 8, 4);
	memcpy(&dst_port, data + 12, 4);
	memcpy(&token, data + 16, 4);
	memcpy(&opcode, data + 20, 4);
	const uint8_t *payload = data + 24;
	uint32_t plen = len - 24;

	lck_mtx_lock(&aadsp_gpr_lock);
	if (waited_token != 0 && token == waited_token && src_port == waited_response_src &&
	    dst_port == waited_response_dst) {
		waited_opcode = opcode;
		waited_word_count = MIN(plen / 4u, 32u);
		if (waited_word_count > 0) {
			memcpy(waited_words, payload, waited_word_count * 4u);
		}
		waited_done = true;
		lck_mtx_unlock(&aadsp_gpr_lock);
		return;
	}
	annibale_gpr_event_fn fn = gpr_event_handler;
	if (waited_token != 0 && fn == NULL) {
		say("unmatched GPR src %#x dst %#x token %u opcode %#x bytes %u; waiting src %#x dst %#x token %u\n",
		    src_port, dst_port, token, opcode, len, waited_response_src, waited_response_dst, waited_token);
	}
	lck_mtx_unlock(&aadsp_gpr_lock);
	if (fn != NULL) {
		(void)fn(src_port, dst_port, opcode, token, payload, plen);
	}
}

static void glink_poll_rx(void);
#include "annibale_adsp_intents.inc"
#include "annibale_adsp_ipcrtr.inc"
#include "annibale_tftp.inc"
#include "annibale_apps_smmu_private.h"
#include "annibale_adsp_fastrpc.inc"

static int adsp_pmic_glink_tx(const void *data, uint32_t len)
{
	if (!adsp_hw_up || glink_our_q == 0 || glink_pmic_our_cid == 0 || data == NULL || len == 0 || len > 512) {
		return -1;
	}
	glink_poll_rx();
	uint32_t iid = 0;
	if (!glink_take_their_intent(&glink_pmic_intents, glink_pmic_our_cid, len, &iid)) {
		return -1;
	}
	uint8_t tx[560];
	uint32_t w0 = GLINK_TX_DATA | ((uint32_t)glink_pmic_our_cid << 16);
	uint32_t left = 0;
	memcpy(tx + 0, &w0, 4);
	memcpy(tx + 4, &iid, 4);
	memcpy(tx + 8, &len, 4);
	memcpy(tx + 12, &left, 4);
	memcpy(tx + 16, data, len);
	if (!glink_q_write(glink_our_q, glink_our_q_size, &glink_tx_write_pos, tx, 16u + len)) {
		glink_complete_their_intent(&glink_pmic_intents, iid, true);
		return -1;
	}
	/* The IPCC-driven GLINK receiver drains replies without a 2 ms busy-poll stall. */
	return 0;
}

/*
 * OnePlus 12 (waffle) read-only ADSP PMIC_RTR_ADSP_APPS battmgr probe (boot-arg waffle_battmgr=1).
 * The stock driver subscribes to notifications with a 28-byte request and
 * reads both battery and USB properties with the same 24-byte GET message.
 */
static bool waffle_battmgr_enabled;
static uint32_t waffle_battmgr_rx_logs;
static unsigned waffle_battmgr_step;
static uint64_t waffle_battmgr_next_poll;

static void
waffle_battmgr_on_rx(const void *data, uint32_t len)
{
	if (!__atomic_load_n(&waffle_battmgr_enabled, __ATOMIC_RELAXED) || len < 12 ||
	    waffle_battmgr_rx_logs >= 96) {
		return;
	}
	uint32_t words[6] = { 0 };
	memcpy(words, data, MIN(len, sizeof(words)));
	if (words[0] != 0x800au) {
		return;
	}
	waffle_battmgr_rx_logs++;
	if (len == sizeof(words) && words[1] == 1 && (words[2] == 0x30 || words[2] == 0x32)) {
		say("waffle: battmgr reply op=%#x property=%u value=%d result=%u\n",
		    words[2], words[3], (int32_t)words[4], words[5]);
	} else {
		say("waffle: battmgr rx len=%u type=%u op=%#x w3=%#x w4=%#x w5=%#x\n",
		    len, words[1], words[2], words[3], words[4], words[5]);
	}
}

static int
waffle_battmgr_send_get(uint32_t opcode, uint32_t property)
{
	const uint32_t msg[6] = { 0x800au, 1u, opcode, 0, property, 0 };
	int rc = adsp_pmic_glink_tx(msg, sizeof(msg));
	say("waffle: battmgr get op=%#x property=%u -> rc=%d\n", opcode, property, rc);
	return rc;
}

static void
waffle_battmgr_poll(void)
{
	static const uint32_t queries[][2] = {
		{ 0x30, 0 },   /* battery status */
		{ 0x30, 4 },   /* capacity */
		{ 0x30, 7 },   /* battery voltage */
		{ 0x30, 9 },   /* battery current */
		{ 0x30, 12 },  /* battery temperature */
		{ 0x32, 0 },   /* USB online */
		{ 0x32, 1 },   /* USB voltage */
		{ 0x32, 3 },   /* USB current */
		{ 0x32, 11 },  /* USB real type */
	};
	if (!__atomic_load_n(&waffle_battmgr_enabled, __ATOMIC_RELAXED) ||
	    glink_pmic_our_cid == 0 || glink_pmic_their_cid == 0) {
		return;
	}
	uint64_t now = mach_absolute_time();
	if (now < waffle_battmgr_next_poll) {
		return;
	}

	int rc;
	if (waffle_battmgr_step == 0) {
		const uint32_t msg[7] = { 0x800au, 2u, 0x04u };
		rc = adsp_pmic_glink_tx(msg, sizeof(msg));
		say("waffle: battmgr subscribe -> rc=%d\n", rc);
	} else {
		const uint32_t *query = queries[waffle_battmgr_step - 1];
		rc = waffle_battmgr_send_get(query[0], query[1]);
	}

	uint64_t delay = NSEC_PER_SEC / 4;
	if (rc != 0) {
		delay = 2ULL * NSEC_PER_SEC;
	} else if (++waffle_battmgr_step > sizeof(queries) / sizeof(queries[0])) {
		waffle_battmgr_step = 1;
		delay = 30ULL * NSEC_PER_SEC;
	}
	uint64_t ticks = 0;
	nanoseconds_to_absolutetime(delay, &ticks);
	waffle_battmgr_next_poll = now + ticks;
}

#define GLINK_REASM_MAX 2048u

struct glink_reasm {
	uint16_t cid;
	uint32_t total_len;
	uint32_t assembled_len;
	bool     in_progress;
	bool     oversize;
	uint8_t  buf[GLINK_REASM_MAX];
};

static struct glink_reasm glink_rx_reasm[2];

static void glink_poll_rx(void)
{
	/* Boot, GPR, PMIC and IPCRTR callers share one receive cursor. */
	for (;;) {
	bool ipcrtr_attach = false;
	uint8_t *ipcrtr_pkt = NULL;
	uint32_t ipcrtr_len = 0;

	lck_mtx_lock(&glink_rx_lock);
	if (glink_their_q == 0) {
		glink_their_q = smem_item(ITEM_GLINK_THEIR_Q, &glink_their_q_size);
		if (glink_their_q == 0 || glink_their_q_size == 0) {
			lck_mtx_unlock(&glink_rx_lock);
			return;
		}
	}
	uint32_t r = 0, w = 0;
	smem_peek(glink_their_read_at, &r, 4);
	smem_peek(glink_their_write_at, &w, 4);

	if (r >= glink_their_q_size || w >= glink_their_q_size) {
		uint32_t ic = __atomic_add_fetch(&adsp_glink_invalid_rx, 1u, __ATOMIC_RELAXED);
		if (ic <= 8u) {
			say("glink rx cursor OOB: r=%u w=%u q_sz=%u\n", r, w, glink_their_q_size);
		}
		if (w < glink_their_q_size) {
			smem_poke(glink_their_read_at, w);
		}
		lck_mtx_unlock(&glink_rx_lock);
		return;
	}

	bool rx_any = false;
	while (r != w && r < glink_their_q_size && w < glink_their_q_size) {
		rx_any = true;
		uint32_t w0 = glink_q_read32(glink_their_q, glink_their_q_size, r);
		uint32_t w1 = glink_q_read32(glink_their_q, glink_their_q_size, r + 4);
		uint16_t cmd = (uint16_t)(w0 & 0xffffu), param = (uint16_t)(w0 >> 16);
		uint64_t step_bytes = 8;
		bool invalid_len = false;

		if (cmd == GLINK_VERSION) {
			glink_send_cmd2(GLINK_VERSION_ACK, param, w1 & 1u);
		} else if (cmd == GLINK_VERSION_ACK) {
			adsp_ipcrtr_request_open();
			if (adsp_fastrpc_wanted) {
				adsp_fastrpc_request_open();
			}
		} else if (cmd == GLINK_CLOSE_ACK || cmd == GLINK_RX_INTENT_REQ_ACK) {
			/* Fixed 8-byte acknowledgment messages. */
		} else if (cmd == GLINK_OPEN) {
			char name[32] = { 0 };
			uint16_t nlen = (uint16_t)(w1 & 0xffffu);
			uint64_t raw_step = (uint64_t)8 + (uint64_t)nlen;
			step_bytes = (raw_step + 7ULL) & ~7ULL;
			if (nlen > 256 || step_bytes > (uint64_t)glink_their_q_size) {
				invalid_len = true;
			} else {
				for (uint16_t i = 0; i < nlen && i < sizeof(name) - 1; i++) {
					smem_peek(glink_their_q + (((uint64_t)r + 8ULL + i) % glink_their_q_size), &name[i], 1);
				}
				glink_send_cmd2(GLINK_OPEN_ACK, param, 0);
				say("glink: the ADSP opens \"%s\" (its channel %u)\n", name, param);
				if (strcmp(name, "adsp_apps") == 0 || strcmp(name, "apr_audio_svc") == 0) {
					glink_gpr_their_cid = param;
					if (glink_gpr_our_cid == 0) {
						glink_gpr_our_cid = 2;
						glink_send_open(glink_gpr_our_cid, name);
					} else {
						glink_queue_intents(glink_gpr_our_cid);
					}
				} else if (strcmp(name, "PMIC_RTR_ADSP_APPS") == 0) {
					glink_pmic_their_cid = param;
					if (glink_pmic_our_cid == 0) {
						glink_pmic_our_cid = 3;
						glink_send_open(glink_pmic_our_cid, name);
					} else {
						glink_queue_intents(glink_pmic_our_cid);
						annibale_pmic_glink_set_tx(adsp_pmic_glink_tx);
					}
				} else if (strcmp(name, "IPCRTR") == 0) {
					adsp_ipcrtr_their_cid = param;
					adsp_ipcrtr_request_open();
					ipcrtr_attach = adsp_ipcrtr_note_ready() || ipcrtr_attach;
				} else if (adsp_fastrpc_wanted) {
					adsp_fastrpc_on_open(name, param);
				}
			}
		} else if (cmd == GLINK_OPEN_ACK) {
			if (param == glink_gpr_our_cid && glink_gpr_their_cid != 0) {
				glink_queue_intents(glink_gpr_our_cid);
			} else if (param == glink_pmic_our_cid && glink_pmic_their_cid != 0) {
				glink_queue_intents(glink_pmic_our_cid);
				annibale_pmic_glink_set_tx(adsp_pmic_glink_tx);
			} else if (param == adsp_ipcrtr_our_cid) {
				adsp_ipcrtr_our_ack = true;
				ipcrtr_attach = adsp_ipcrtr_note_ready() || ipcrtr_attach;
			} else {
				adsp_fastrpc_on_open_ack(param);
			}
		} else if (cmd == GLINK_CLOSE) {
			glink_send_cmd2(GLINK_CLOSE_ACK, param, 0);
		} else if (cmd == GLINK_RX_INTENT_REQ) {
			glink_send_cmd2(GLINK_RX_INTENT_REQ_ACK, param, 1);
			if (param == glink_gpr_their_cid && glink_gpr_our_cid != 0) {
				glink_queue_intents(glink_gpr_our_cid);
			} else if (param == glink_pmic_their_cid && glink_pmic_our_cid != 0) {
				glink_queue_intents(glink_pmic_our_cid);
			} else if (param == adsp_ipcrtr_their_cid && adsp_ipcrtr_our_cid != 0) {
				adsp_ipcrtr_queue_intents(adsp_ipcrtr_our_cid);
			} else {
				adsp_fastrpc_on_intent_req(param);
			}
		} else if (cmd == GLINK_INTENT) {
			uint32_t count = w1;
			uint64_t raw_step = (uint64_t)8 + 8ULL * (uint64_t)count;
			step_bytes = (raw_step + 7ULL) & ~7ULL;
			if (count > 64 || step_bytes > (uint64_t)glink_their_q_size) {
				invalid_len = true;
			} else {
				for (uint32_t i = 0; i < count; i++) {
					uint32_t sz = glink_q_read32(glink_their_q, glink_their_q_size, r + 8 + 8 * i);
					uint32_t iid = glink_q_read32(glink_their_q, glink_their_q_size, r + 12 + 8 * i);
					if (param == glink_pmic_their_cid) {
						glink_add_their_intent(&glink_pmic_intents, iid, sz);
					} else if (param == glink_gpr_their_cid) {
						glink_add_their_intent(&glink_gpr_intents, iid, sz);
						say("GPR intent id %u size %u\n", iid, sz);
					} else if (param == adsp_ipcrtr_their_cid && adsp_ipcrtr_their_cid != 0) {
						glink_add_their_intent(&adsp_ipcrtr_intents, iid, sz);
					} else {
						adsp_fastrpc_on_intent(param, iid, sz);
					}
				}
			}
		} else if (cmd == GLINK_RX_DONE || cmd == GLINK_DONE_REUSE) {
			if (param == glink_pmic_their_cid) glink_complete_their_intent(&glink_pmic_intents, w1, cmd == GLINK_DONE_REUSE);
			else if (param == glink_gpr_their_cid) glink_complete_their_intent(&glink_gpr_intents, w1, cmd == GLINK_DONE_REUSE);
			else if (param == adsp_ipcrtr_their_cid && adsp_ipcrtr_their_cid != 0) glink_complete_their_intent(&adsp_ipcrtr_intents, w1, cmd == GLINK_DONE_REUSE);
			else if (param == adsp_fastrpc_their_cid && adsp_fastrpc_their_cid != 0) adsp_fastrpc_on_tx_done(w1, cmd == GLINK_DONE_REUSE);
		} else if (cmd == GLINK_TX_DATA || cmd == GLINK_TX_DATA_CONT) {
			uint32_t chunk = glink_q_read32(glink_their_q, glink_their_q_size, r + 8);
			uint32_t left = glink_q_read32(glink_their_q, glink_their_q_size, r + 12);
			uint64_t raw_step = (uint64_t)16 + (uint64_t)chunk;
			step_bytes = (raw_step + 7ULL) & ~7ULL;
			if (chunk > glink_their_q_size || step_bytes > (uint64_t)glink_their_q_size) {
				invalid_len = true;
			} else {
				struct glink_reasm *reasm = NULL;
				if (param == glink_gpr_their_cid && glink_gpr_their_cid != 0) {
					reasm = &glink_rx_reasm[0];
				} else if (param == glink_pmic_their_cid && glink_pmic_their_cid != 0) {
					reasm = &glink_rx_reasm[1];
				}

				if (param == adsp_ipcrtr_their_cid && adsp_ipcrtr_their_cid != 0) {
					adsp_ipcrtr_rx_chunk(cmd, param, glink_their_q, glink_their_q_size, r,
					    chunk, left, &ipcrtr_pkt, &ipcrtr_len);
				} else if (param == adsp_fastrpc_their_cid && adsp_fastrpc_their_cid != 0) {
					(void)adsp_fastrpc_rx_chunk(cmd, param, glink_their_q, glink_their_q_size, r, chunk, left);
				} else if (reasm != NULL) {
					if (cmd == GLINK_TX_DATA) {
						uint64_t total = (uint64_t)chunk + (uint64_t)left;
						if (total > GLINK_REASM_MAX || total == 0) {
							reasm->in_progress = true;
							reasm->oversize = true;
							reasm->cid = param;
							reasm->total_len = 0;
							reasm->assembled_len = 0;
						} else {
							reasm->in_progress = true;
							reasm->oversize = false;
							reasm->cid = param;
							reasm->total_len = (uint32_t)total;
							for (uint32_t i = 0; i < chunk; i++) {
								smem_peek(glink_their_q + (((uint64_t)r + 16ULL + i) % glink_their_q_size),
								    &reasm->buf[i], 1);
							}
							reasm->assembled_len = chunk;
							if (left == 0) {
								if (param == glink_gpr_their_cid) {
									handle_incoming_gpr(reasm->buf, reasm->assembled_len);
								} else {
									annibale_pmic_glink_rx(reasm->buf, reasm->assembled_len);
									waffle_battmgr_on_rx(reasm->buf, reasm->assembled_len);
								}
								reasm->in_progress = false;
							}
						}
					} else { /* GLINK_TX_DATA_CONT */
						if (reasm->in_progress && reasm->cid == param) {
							if (reasm->oversize) {
								if (left == 0) {
									reasm->in_progress = false;
									reasm->oversize = false;
								}
							} else if ((uint64_t)reasm->assembled_len + (uint64_t)chunk > (uint64_t)reasm->total_len ||
							    (uint64_t)reasm->assembled_len + (uint64_t)chunk > GLINK_REASM_MAX) {
								reasm->oversize = true;
								if (left == 0) {
									reasm->in_progress = false;
									reasm->oversize = false;
								}
							} else {
								for (uint32_t i = 0; i < chunk; i++) {
									smem_peek(glink_their_q + (((uint64_t)r + 16ULL + i) % glink_their_q_size),
									    &reasm->buf[reasm->assembled_len + i], 1);
								}
								reasm->assembled_len += chunk;
								if (left == 0) {
									if (reasm->assembled_len == reasm->total_len) {
										if (param == glink_gpr_their_cid) {
											handle_incoming_gpr(reasm->buf, reasm->assembled_len);
										} else {
											annibale_pmic_glink_rx(reasm->buf, reasm->assembled_len);
											waffle_battmgr_on_rx(reasm->buf, reasm->assembled_len);
										}
									}
									reasm->in_progress = false;
								}
							}
						}
					}
				}
				if (left == 0) {
					uint16_t our_cid = adsp_glink_our_cid_for(param);
					if (our_cid != 0) {
						glink_send_cmd2(GLINK_DONE_REUSE, our_cid, w1);
					}
				}
			}
		} else {
			invalid_len = true;
		}

		if (invalid_len || step_bytes == 0 || step_bytes > (uint64_t)glink_their_q_size) {
			uint32_t ic = __atomic_add_fetch(&adsp_glink_invalid_rx, 1u, __ATOMIC_RELAXED);
			if (ic <= 8u) {
				say("glink rx invalid frame: cmd=%u param=%u w1=%#x step=%llu r=%u w=%u\n",
				    cmd, param, w1, (unsigned long long)step_bytes, r, w);
			}
			r = w;
			smem_poke(glink_their_read_at, r);
			break;
		}

		r = (uint32_t)(((uint64_t)r + step_bytes) % (uint64_t)glink_their_q_size);
		smem_poke(glink_their_read_at, r);
		if (ipcrtr_attach || ipcrtr_pkt != NULL || (adsp_fastrpc_has_pending() && !adsp_fastrpc_rx_has_space())) break;
		smem_peek(glink_their_write_at, &w, 4);
	}
	lck_mtx_unlock(&glink_rx_lock);
	if (rx_any) {
		glink_last_rx_us = now_us();
	}
	/* kfree_data clears ipcrtr_pkt; decide whether to drain more before releasing it. */
	if (!ipcrtr_attach && ipcrtr_pkt == NULL) break;
	if (ipcrtr_attach) {
		say("SMEM GLINK IPCRTR up with ADSP (node %u, rcid=%u)\n", QRTR_NODE_ADSP, adsp_ipcrtr_their_cid);
		annibale_qrtr_attach_node(QRTR_NODE_ADSP, adsp_qrtr_send);
	}
	if (ipcrtr_pkt != NULL) {
		__atomic_add_fetch(&adsp_ipcrtr_rx_pkts, 1u, __ATOMIC_RELAXED);
		annibale_qrtr_input(ipcrtr_pkt, ipcrtr_len);
		kfree_data(ipcrtr_pkt, ipcrtr_len);
	}
	}
}

static bool glink_init_queues(bool cold_boot)
{
	lck_mtx_lock(&annibale_smem_alloc_lock);
	uint32_t desc = smem_alloc_item(ITEM_GLINK_DESC, 32);
	uint32_t our_q = smem_alloc_item(ITEM_GLINK_OUR_Q, GLINK_QUEUE_SIZE);
	lck_mtx_unlock(&annibale_smem_alloc_lock);
	if (desc == 0 || our_q == 0) {
		return false;
	}
	glink_our_read_at = desc + 0;
	glink_our_write_at = desc + 4;
	glink_their_read_at = desc + 8;
	glink_their_write_at = desc + 12;
	glink_our_q = our_q;
	glink_our_q_size = GLINK_QUEUE_SIZE;
	if (cold_boot) {
		smem_poke(glink_our_write_at, 0);
		smem_poke(glink_their_read_at, 0);
		glink_tx_write_pos = 0;
	} else {
		glink_tx_write_pos = 0;
		smem_peek(glink_our_write_at, &glink_tx_write_pos, 4);
	}
	glink_their_q = smem_item(ITEM_GLINK_THEIR_Q, &glink_their_q_size);
	bzero(glink_rx_reasm, sizeof(glink_rx_reasm));
	adsp_ipcrtr_reset();
	adsp_fastrpc_reset();
	glink_send_cmd2(GLINK_VERSION, 1, 1);
	return true;
}

bool annibale_adsp_gpr_send(const void *pkt, uint32_t len, uint32_t wait_ms,
    uint32_t *rsp_opcode, uint32_t *rsp_words, uint32_t max_words)
{
	if (pkt == NULL || len < 24 || len > 544 || !adsp_hw_up ||
	    glink_our_q == 0 || glink_gpr_our_cid == 0 || glink_gpr_their_cid == 0) {
		return false;
	}
	lck_mtx_lock(&aadsp_tx_lock);
	const uint8_t *bytes = (const uint8_t *)pkt;
	uint32_t token = 0, request_opcode = 0, request_src = 0, request_dst = 0;
	memcpy(&request_src, bytes + 8, 4);
	memcpy(&request_dst, bytes + 12, 4);
	memcpy(&token, bytes + 16, 4);
	memcpy(&request_opcode, bytes + 20, 4);
	bool sent = false;

	lck_mtx_lock(&aadsp_gpr_lock);
	if (wait_ms > 0) {
		waited_token = token;
		waited_done = false;
		waited_opcode = 0;
		waited_word_count = 0;
		waited_response_src = request_dst;
		waited_response_dst = request_src;
	}
	lck_mtx_unlock(&aadsp_gpr_lock);

	ipcc_ring(IPCC_CLIENT_LPASS, IPCC_SIGNAL_GLINK);

	if (adsp_hw_up && glink_our_q != 0 && glink_gpr_our_cid != 0) {
		uint8_t tx[560];
		uint32_t iid = 0;
		if (16u + len <= sizeof(tx) &&
		    glink_take_their_intent(&glink_gpr_intents, glink_gpr_our_cid, len, &iid)) {
			uint32_t w0 = GLINK_TX_DATA | ((uint32_t)glink_gpr_our_cid << 16);
			uint32_t left = 0;
			memcpy(tx + 0, &w0, 4);
			memcpy(tx + 4, &iid, 4);
			memcpy(tx + 8, &len, 4);
			memcpy(tx + 12, &left, 4);
			memcpy(tx + 16, bytes, len);
			sent = glink_q_write(glink_our_q, glink_our_q_size, &glink_tx_write_pos, tx, 16u + len);
			if (!sent) {
				glink_complete_their_intent(&glink_gpr_intents, iid, true);
				say("GPR queue full request %#x token %u intent %u bytes %u\n", request_opcode, token, iid, len);
			}
		} else {
			say("GPR intent unavailable request %#x token %u bytes %u\n", request_opcode, token, len);
		}
	}
	if (!sent) {
		lck_mtx_lock(&aadsp_gpr_lock);
		waited_token = 0;
		lck_mtx_unlock(&aadsp_gpr_lock);
		lck_mtx_unlock(&aadsp_tx_lock);
		return false;
	}
	if (wait_ms == 0) {
		lck_mtx_unlock(&aadsp_tx_lock);
		return true;
	}

	uint64_t t0 = now_us();
	bool ok = false;
	while (now_us() - t0 < (uint64_t)wait_ms * 1000ULL) {
		if (adsp_hw_up) {
			glink_poll_rx();
		}
		lck_mtx_lock(&aadsp_gpr_lock);
		if (waited_done) {
			if (rsp_opcode != NULL) {
				*rsp_opcode = waited_opcode;
			}
			if (rsp_words != NULL && max_words > 0) {
				memcpy(rsp_words, waited_words, MIN(waited_word_count, max_words) * 4u);
			}
			waited_token = 0;
			ok = waited_opcode == GPR_BASIC_RSP_RESULT && waited_word_count >= 2 &&
			    waited_words[0] == request_opcode && waited_words[1] == 0;
			if (request_opcode == APM_CMD_GET_SPF_STATE)
				ok = waited_opcode == APM_CMD_RSP_GET_SPF_STATE && waited_word_count >= 1;
			else if (request_opcode == OP_MEM_MAP)
				ok = waited_opcode == OP_MEM_MAP_DONE && waited_word_count >= 1;
			else if (request_opcode == OP_WRITE)
				ok = waited_opcode == OP_WRITE_DONE && waited_word_count >= 8;
			else if (request_opcode == OP_READ_BUF)
				ok = waited_opcode == OP_READ_BUF_DONE && waited_word_count >= 14;
			else if (request_opcode == PRM_CMD_REQUEST_HW_RSC)
				ok = waited_opcode == PRM_CMD_RSP_REQUEST_HW_RSC &&
				    ((waited_word_count >= 2 && waited_words[1] == 0) ||
				     (waited_word_count == 1 && waited_words[0] == 0));
			lck_mtx_unlock(&aadsp_gpr_lock);
			break;
		}
		lck_mtx_unlock(&aadsp_gpr_lock);
		sleep_us(200);
	}
	lck_mtx_lock(&aadsp_gpr_lock);
	if (!ok) {
		say("GPR wait failed request %#x token %u matched %u rsp %#x words %u first %#x second %#x elapsed %llu us\n",
		    request_opcode, token, waited_done, waited_opcode, waited_word_count,
		    waited_word_count > 0 ? waited_words[0] : 0, waited_word_count > 1 ? waited_words[1] : 0,
		    now_us() - t0);
	} else if (request_opcode == APM_CMD_GET_SPF_STATE) {
		say("GPR state reply token %u elapsed %llu us\n", token, now_us() - t0);
	}
	waited_token = 0;
	lck_mtx_unlock(&aadsp_gpr_lock);
	lck_mtx_unlock(&aadsp_tx_lock);
	return ok;
}

void annibale_adsp_set_gpr_event(annibale_gpr_event_fn handler)
{
	lck_mtx_lock(&aadsp_gpr_lock);
	gpr_event_handler = handler;
	lck_mtx_unlock(&aadsp_gpr_lock);
}

bool annibale_adsp_ready(void) { return adsp_inited; }
bool annibale_adsp_is_hw_up(void) { return adsp_hw_up; }

void
annibale_adsp_poll_rx(void)
{
	if (!adsp_hw_up || adsp_stopped) {
		return;
	}
	glink_poll_rx();
}
bool annibale_adsp_gpr_ready(void)
{
	bool ready = false;
	lck_mtx_lock(&glink_intent_lock);
	ready = glink_gpr_intents.head != NULL;
	lck_mtx_unlock(&glink_intent_lock);
	return adsp_hw_up && glink_our_q != 0 && glink_gpr_our_cid != 0 && glink_gpr_their_cid != 0 && ready;
}

/* ---- Background ADSP boot & GLINK poll thread ------------------------------------------------ */

#include "annibale_adsp_smp2p.inc"

static void
adsp_read_crash_reason(char *out, size_t cap)
{
	if (out == NULL || cap == 0) {
		return;
	}
	uint32_t sz = 0;
	uint32_t at = smem_item(ITEM_CRASH_REASON, &sz);
	if (at == 0) {
		at = smem_item_in_partition(SMEM_GLOBAL, SMEM_GLOBAL, ITEM_CRASH_REASON, &sz);
	}
	if (at == 0 || sz == 0) {
		strlcpy(out, "none", cap);
		return;
	}
	uint32_t n = MIN(sz, (uint32_t)(cap - 1u));
	uint8_t raw[128];
	if (n > sizeof(raw)) {
		n = sizeof(raw);
	}
	if (!smem_peek(at, raw, n)) {
		strlcpy(out, "unreadable", cap);
		return;
	}
	size_t pos = 0;
	for (uint32_t i = 0; i < n && pos + 1u < cap; i++) {
		uint8_t c = raw[i];
		if (c == 0) {
			break;
		}
		if (c == '\r' || c == '\n') {
			out[pos++] = ' ';
		} else if (c >= 0x20u && c <= 0x7eu) {
			out[pos++] = (char)c;
		} else {
			out[pos++] = '.';
		}
	}
	while (pos > 0 && out[pos - 1] == ' ') {
		pos--;
	}
	out[pos] = '\0';
	if (pos == 0) {
		strlcpy(out, "none", cap);
	}
}

static volatile uint32_t adsp_rung;     /* the ADSP's doorbells so far */

static void annibale_adsp_boot_thread(void *arg __unused, wait_result_t w __unused)
{
	bool rails_held = false;

	smp2p_init_ours();
	if (smp2p_adsp_has(DSP_READY)) {
		say("SM8750 LPASS ADSP already running in SMEM (SMP2P slave-kernel READY)\n");
		(void)glink_init_queues(false);
		adsp_hw_up = true;
	} else {
		uint32_t try_boot = 1;
		PE_parse_boot_argn("annibale_adsp", &try_boot, sizeof(try_boot));
		if (try_boot != 0) {
			/* Let Adreno 830 GPU finish TrustZone SCM zap authentication first so PAS SMC calls do not contend. */
			extern bool adreno8_init_done;
			unsigned gpu_wait = 0, vol_wait = 0;
			for (; gpu_wait < 120 && !adreno8_init_done; gpu_wait++) {
				sleep_ms(100);
			}
			uint64_t probe_sz = 0;
			bool on_volume = false;
			for (; vol_wait < 50 &&
			    !(on_volume = annibale_ufs_fat16_fw_read("adsp_dtb.mdt", &probe_sz, NULL, 0)); vol_wait++) {
				sleep_ms(100);
			}
			say("boot: waited %u ms for the GPU (%s); adsp_dtb.mdt %s on the modem volume (%llu B) after %u ms more\n",
			    gpu_wait * 100, adreno8_init_done ? "done" : "not done", on_volume ? "found" : "not found",
			    probe_sz, vol_wait * 100);
			struct fw_image dtb_fw = {0}, main_fw = {0};
			if (fw_load_mdt("adsp_dtb", ADSP_DTB_MEMORY, ADSP_DTB_MEMORY_SIZE, &dtb_fw) &&
			    fw_load_mdt("adsp", ADSP_MEMORY, ADSP_MEMORY_SIZE, &main_fw)) {
				say("loaded adsp_dtb.mdt (%u segs, %#x B) and adsp.mdt (%u segs, %#x B)\n",
				    dtb_fw.segments, dtb_fw.size, main_fw.segments, main_fw.size);
				rails_held = true;
				(void)vote_adsp_rails(384);
				(void)annibale_aoss_send_msg("{class: image, res: load_state, name: adsp, val: on}");
				if (pas_stage_and_setup("adsp_dtb", PAS_ADSP_DTB, ADSP_DTB_MEMORY, ADSP_DTB_MEMORY_SIZE, &dtb_fw) &&
				    pas_stage_and_setup("adsp", PAS_ADSP, ADSP_MEMORY, ADSP_MEMORY_SIZE, &main_fw)) {
					uint64_t r1 = 0;
					(void)glink_init_queues(true);
					int rc = scm_pas_call(SCM_PAS_AUTH_AND_RESET, 1u, PAS_ADSP_DTB, 0, 0, &r1);
					say("boot: AUTH_AND_RESET(adsp_dtb) returned %d/%#llx\n", rc, r1);
					rc = scm_pas_call(SCM_PAS_AUTH_AND_RESET, 1u, PAS_ADSP, 0, 0, &r1);
					say("boot: AUTH_AND_RESET(adsp) returned %d/%#llx\n", rc, r1);
					if (rc == 0 && r1 == 0) {
						for (unsigned ms = 0; ms < 3000; ms += 20) {
							if (smp2p_adsp_has(DSP_READY)) {
								adsp_hw_up = true;
								say("SM8750 LPASS ADSP authenticated and READY in %u ms\n", ms);
								break;
							}
							sleep_ms(20);
						}
						if (!adsp_hw_up) {
							say("boot: no SMP2P READY from the ADSP 3 s after AUTH_AND_RESET\n");
						}
					}
				} else {
					say("boot: PAS staging failed; the ADSP was not reset\n");
				}
			} else {
				say("boot: the ADSP firmware did not load (see the lines above)\n");
			}
			fw_release(&dtb_fw);
			fw_release(&main_fw);
		}
	}

	if (!adsp_hw_up) {
		say("ADSP is not ready; audio transport unavailable\n");
		thread_terminate(current_thread());
		return;
	}
	if (annibale_platform_is_waffle()) {
		/*
		 * waffle_adsp=1 (OnePlus 12): the ADSP up and GLINK answered -- its channels go to the log as it
		 * opens them. The K90's TFTP is not this phone's; its FastRPC (the SMMU streams of compute-cb@4,
		 * 0x1004/0x80 and 0x1044/0x20 on SM8650 as on SM8750) only with waffle_sensors=1, for the sensors PD.
		 */
		uint32_t battmgr = 0;
		/* battmgr=1 feeds live telemetry in annibale_battery.c / annibale_waffle_qbg.inc;
		 * keep the legacy 30 s raw dump probe on battmgr>=2 so the two do not contend. */
		if (PE_parse_boot_argn("waffle_battmgr", &battmgr, sizeof(battmgr)) && battmgr >= 2) {
			__atomic_store_n(&waffle_battmgr_enabled, true, __ATOMIC_RELAXED);
		}
		bool rings = annibale_ipcc_listen(IPCC_CLIENT_LPASS, IPCC_SIGNAL_GLINK, &adsp_rung) &&
		    annibale_ipcc_listen(IPCC_CLIENT_LPASS, IPCC_SIGNAL_SMP2P, &adsp_rung);
		say("waffle: the ADSP is up; GLINK%s\n", adsp_fastrpc_wanted ? " and FastRPC (waffle_sensors=1)" : " only");
		while (!adsp_stopped) {
			uint32_t rung = __atomic_load_n(&adsp_rung, __ATOMIC_ACQUIRE);
			uint32_t smp_val = 0;

			if (smp2p_adsp_read_val(&smp_val)) {
				uint32_t prev = __atomic_load_n(&adsp_last_smp2p_val, __ATOMIC_RELAXED);
				if (smp_val != prev) {
					say("SMP2P slave-kernel 0x%x -> 0x%x\n", prev, smp_val);
					if (prev != 0 && ((smp_val & DSP_READY) == 0 ||
					    ((smp_val ^ prev) & ~DSP_HANDOVER) != 0)) {
						char cr[96];
						adsp_read_crash_reason(cr, sizeof(cr));
						say("ADSP state change crash_reason='%s'\n", cr);
					}
					__atomic_store_n(&adsp_last_smp2p_val, smp_val, __ATOMIC_RELEASE);
				}
				if (rails_held && (smp_val & DSP_HANDOVER) != 0) {
					rails_held = !vote_adsp_rails(0);
					say("ADSP handover, rail votes %s\n", rails_held ? "not taken back" : "taken back");
				}
			}
			glink_poll_rx();
			waffle_battmgr_poll();
			if (adsp_fastrpc_wanted) {
				adsp_fastrpc_thread_start();
			}
			extern bool annibale_mic_is_active(void);
			bool streaming = annibale_audio_reach_is_streaming() || annibale_mic_is_active();
			bool active = annibale_audio_reach_is_active() || streaming;
			if (rings) {
				if (streaming) {
					uint64_t deadline = 0;
					clock_interval_to_deadline(4u, NSEC_PER_MSEC, &deadline);
					assert_wait_deadline((event_t)(uintptr_t)&adsp_rung, THREAD_UNINT, deadline);
					if (__atomic_load_n(&adsp_rung, __ATOMIC_ACQUIRE) != rung) {
						clear_wait(current_thread(), THREAD_AWAKENED);
					} else {
						thread_block(THREAD_CONTINUE_NULL);
					}
				} else {
					bool fast_poll = active || glink_gpr_our_cid == 0 ||
					    (adsp_fastrpc_wanted && !annibale_display_is_off());
					uint32_t wait_ms = fast_poll ? 20u :
					    (annibale_display_is_off() ? 1000u : 250u);
					annibale_ipcc_wait(&adsp_rung, rung, wait_ms);
				}
			} else {
				uint64_t tnow = now_us();
				if (active) {
					sleep_us(500);
				} else if (glink_last_rx_us != 0 && tnow >= glink_last_rx_us &&
				    tnow - glink_last_rx_us < 20000ULL) {
					sleep_ms(1);
				} else {
					sleep_ms(annibale_display_is_off() ? 80 : 20);
				}
			}
		}
		thread_terminate(current_thread());
		return;
	}
	annibale_tftp_start(TFTP_INST_ADSP);
	bool rings = annibale_ipcc_listen(IPCC_CLIENT_LPASS, IPCC_SIGNAL_GLINK, &adsp_rung) &&
	    annibale_ipcc_listen(IPCC_CLIENT_LPASS, IPCC_SIGNAL_SMP2P, &adsp_rung);
	for (;;) {
		uint32_t rung = __atomic_load_n(&adsp_rung, __ATOMIC_ACQUIRE);

		if (rails_held && smp2p_adsp_has(DSP_HANDOVER)) {
			rails_held = !vote_adsp_rails(0);
			say("ADSP handover, rail votes %s\n", rails_held ? "not taken back" : "taken back");
		}
		glink_poll_rx();
		adsp_fastrpc_thread_start();
		annibale_tftp_poll(glink_poll_rx);
		if (rings) {
			annibale_ipcc_wait(&adsp_rung, rung, annibale_audio_reach_is_active() || glink_gpr_our_cid == 0 ? 20 : 1000);
		} else {
			sleep_ms(annibale_audio_reach_is_active() ? 1 : (glink_gpr_our_cid == 0 ? 5 : 20));
		}
	}
}

/*
 * loader_return_timer (osfmk/arm64/loader_return.c), on the OnePlus 12 only: the ADSP that waffle_adsp=1
 * started is shut down through TrustZone (PAS shutdown of the ADSP, then its DTB) before the kernel hands
 * the phone back. R14b, with the ADSP running, never came back to the loader. waffle_adsp_stop=0 leaves it.
 */
void annibale_adsp_stop(void);

void
annibale_adsp_stop(void)
{
	uint32_t on = 1;
	uint64_t r1 = 0;
	int rc;

	if (!annibale_platform_is_waffle() || !adsp_hw_up || adsp_stopped) {
		return;
	}
	PE_parse_boot_argn("waffle_adsp_stop", &on, sizeof(on));
	if (on == 0) {
		say("waffle: the ADSP is left running for the return (waffle_adsp_stop=0)\n");
		return;
	}
	adsp_stopped = true;
	sleep_ms(50);   /* the boot thread's last GLINK poll */
	rc = scm_pas_call(SCM_PAS_SHUTDOWN, 1u, PAS_ADSP, 0, 0, &r1);
	say("waffle: return: PAS_SHUTDOWN(adsp) returned %d/%#llx\n", rc, r1);
	rc = scm_pas_call(SCM_PAS_SHUTDOWN, 1u, PAS_ADSP_DTB, 0, 0, &r1);
	say("waffle: return: PAS_SHUTDOWN(adsp_dtb) returned %d/%#llx\n", rc, r1);
	(void)annibale_aoss_send_msg("{class: image, res: load_state, name: adsp, val: off}");
	adsp_hw_up = false;
}

void annibale_adsp_init(void)
{
	lck_mtx_lock(&aadsp_lock);
	if (adsp_inited) {
		lck_mtx_unlock(&aadsp_lock);
		return;
	}
	smem_mapped_at_init = smem_ensure();
	adsp_inited = true;
	if (annibale_platform_is_waffle()) {
		uint32_t sensors = 0;

		adsp_fastrpc_wanted = PE_parse_boot_argn("waffle_sensors", &sensors, sizeof(sensors)) && sensors == 1;
	}
	lck_mtx_unlock(&aadsp_lock);

	thread_t th;
	kern_return_t kr = annibale_platform_is_waffle() ?
	    kernel_thread_start_priority(annibale_adsp_boot_thread, NULL, 92, &th) :
	    kernel_thread_start(annibale_adsp_boot_thread, NULL, &th);
	if (kr == KERN_SUCCESS) {
		thread_set_thread_name(th, "annibale-adsp-boot");
		thread_deallocate(th);
	}
}

SYSCTL_DECL(_kern_annibale);

static int
adsp_status_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	uint32_t our_r = 0, our_w = 0, their_r = 0, their_w = 0, smp_val = 0;
	if (smem_base != NULL) {
		if (glink_our_read_at != 0) smem_peek(glink_our_read_at, &our_r, 4);
		if (glink_our_write_at != 0) smem_peek(glink_our_write_at, &our_w, 4);
		if (glink_their_read_at != 0) smem_peek(glink_their_read_at, &their_r, 4);
		if (glink_their_write_at != 0) smem_peek(glink_their_write_at, &their_w, 4);
		(void)smp2p_adsp_read_val(&smp_val);
	}
	uint64_t lrx = glink_last_rx_us;
	uint64_t tnow = now_us();
	uint64_t last_rx_ms = (lrx != 0 && tnow >= lrx) ? (tnow - lrx) / 1000ULL : 0ULL;
	char cr[96];
	adsp_read_crash_reason(cr, sizeof(cr));
	char text[384];
	int n = snprintf(text, sizeof(text),
	    "hw_up=%u stopped=%u smp2p=0x%x ours=0x%x rung=%u our=%u/%u their=%u/%u last_rx_ms=%llu "
	    "gpr_cid=%u/%u ipcrtr_cid=%u/%u gpr_rx=%u ipcrtr_rx=%u inv=%u tx_full=%u "
	    "fastrpc_root=%d fastrpc_sns=%d crash=%s",
	    adsp_hw_up ? 1u : 0u, adsp_stopped ? 1u : 0u, smp_val, smp2p_our_val,
	    __atomic_load_n(&adsp_rung, __ATOMIC_ACQUIRE),
	    our_r, our_w, their_r, their_w, (unsigned long long)last_rx_ms,
	    glink_gpr_our_cid, glink_gpr_their_cid,
	    adsp_ipcrtr_our_cid, adsp_ipcrtr_their_cid,
	    __atomic_load_n(&adsp_gpr_rx_pkts, __ATOMIC_ACQUIRE),
	    __atomic_load_n(&adsp_ipcrtr_rx_pkts, __ATOMIC_ACQUIRE),
	    __atomic_load_n(&adsp_glink_invalid_rx, __ATOMIC_ACQUIRE),
	    __atomic_load_n(&adsp_glink_tx_full, __ATOMIC_ACQUIRE),
	    (int)adsp_fastrpc_root.stage, (int)adsp_fastrpc_sns.stage, cr);
	return SYSCTL_OUT(req, text, MIN((size_t)n + 1u, sizeof(text)));
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, adsp_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, adsp_status_sysctl, "A", "ADSP GLINK/SMP2P/FastRPC status and SMEM crash reason");
