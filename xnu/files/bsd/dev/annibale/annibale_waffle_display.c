/*
 * OnePlus 12 (waffle, SM8650): what the boot firmware left the display doing, read only.
 *
 * The panel (AA545 family, DSC command mode, 1440x3168, 60/90/120 Hz timings in the device tree)
 * refreshes on its own clock and tells the display engine through TE; frames go out only when the
 * engine is kicked or auto-refresh is on. Before anything drives the panel at 120 Hz this answers:
 * which rate does it run at now, is the boot loader's auto-refresh on, and do the blocks answer.
 *
 * Addresses: the phone's device tree (qcom,mdss_mdp@ae00000 with INTF1 at +0x36000,
 * qcom,mdss_dsi_ctrl0@ae94000 "dsi-ctrl-hw-v2.8", clock-controller@af00000) and the display clock
 * controller's offsets from mainline dispcc-sm8550.c, which also serves "qcom,sm8650-dispcc".
 * The INTF register offsets are the ones MiniFramebufferFlip.inc uses on SM8750 (same INTF layout).
 *
 * Boot-arg waffle_display=1. No register is written.
 */

#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/annibale_input.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

void annibale_waffle_display_probe(void);

#define DISPCC_PHYS             0x0af00000UL
#define DISPCC_SIZE             0x10000UL
#define DISPCC_PCLK0_CBCR       0x8004u
#define DISPCC_MDP_CBCR         0x800cu
#define DISPCC_VSYNC_CBCR       0x8024u
#define DISPCC_BYTE0_CBCR       0x8028u
#define DISPCC_ESC0_CBCR        0x8038u
#define DISPCC_AHB_CBCR         0x80a4u
#define DISPCC_MDSS_GDSCR       0x9000u
#define CBCR_OFF                (1u << 31)
#define GDSC_ON                 (1u << 31)

#define MDSS_PHYS               0x0ae00000UL
#define MDSS_SIZE               0x40000UL
#define MDP_HW_VERSION          0x1000u
#define INTF1                   0x36000u        /* the DSI0 node's mdp_intf_base 0xae36000 */
#define INTF_MDP_FRAMES         0xa4u
#define INTF_FRAME_COUNT        0xacu
#define INTF_TEAR_VSYNC         0x288u
#define INTF_TEAR_COUNT         0x298u
#define INTF_AUTOREFRESH        0x2b4u

#define DSI0_PHYS               0x0ae94000UL
#define DSI_SIZE                0x1000UL
#define DSI_HW_VERSION          0x000u
#define DSI_CTRL                0x004u
#define DSI_STATUS              0x008u

static vm_offset_t dispcc, mdss, dsi;

static uint32_t
rd(vm_offset_t base, uint32_t offset, const char *what)
{
	uint32_t v;

	printf("waffle-display: read %s\n", what);
	v = *(volatile uint32_t *)(base + offset);
	printf("waffle-display:   %s = %#x\n", what, v);
	return v;
}

static bool
clock_on(uint32_t offset, const char *what)
{
	uint32_t v = rd(dispcc, offset, what);

	return v != UINT32_MAX && (v & CBCR_OFF) == 0;
}

void
annibale_waffle_display_probe(void)
{
	uint32_t asked = 0, f0, t0, m0, f1, t1, m1;
	uint64_t a, b, ns;

	if (!annibale_platform_is_waffle() || !PE_parse_boot_argn("waffle_display", &asked, sizeof(asked)) || asked == 0) {
		return;
	}
	dispcc = ml_io_map(DISPCC_PHYS, DISPCC_SIZE);
	if (dispcc == 0) {
		printf("waffle-display: cannot map the display clock controller\n");
		return;
	}
	uint32_t gdsc = rd(dispcc, DISPCC_MDSS_GDSCR, "dispcc mdss gdscr");
	bool ahb = clock_on(DISPCC_AHB_CBCR, "dispcc mdss_ahb");
	bool mdp = clock_on(DISPCC_MDP_CBCR, "dispcc mdss_mdp");
	bool vsync = clock_on(DISPCC_VSYNC_CBCR, "dispcc mdss_vsync");
	bool byte0 = clock_on(DISPCC_BYTE0_CBCR, "dispcc mdss_byte0");
	bool esc0 = clock_on(DISPCC_ESC0_CBCR, "dispcc mdss_esc0");
	bool pclk0 = clock_on(DISPCC_PCLK0_CBCR, "dispcc mdss_pclk0");

	printf("waffle-display: MDSS power %s; clocks ahb %d mdp %d vsync %d byte0 %d esc0 %d pclk0 %d\n",
	    (gdsc & GDSC_ON) ? "on" : "off", ahb, mdp, vsync, byte0, esc0, pclk0);
	if (gdsc == UINT32_MAX || (gdsc & GDSC_ON) == 0 || !ahb || !mdp) {
		/* the display engine's registers answer only with its power and these two clocks */
		printf("waffle-display: the display engine is not running as the boot loader should have left it: stopping\n");
		return;
	}
	mdss = ml_io_map(MDSS_PHYS, MDSS_SIZE);
	if (mdss == 0) {
		printf("waffle-display: cannot map MDSS\n");
		return;
	}
	rd(mdss, 0, "mdss hw version");
	rd(mdss, MDP_HW_VERSION, "mdp hw version");
	rd(mdss, INTF1 + INTF_TEAR_VSYNC, "intf1 tear vsync");
	uint32_t autorefresh = rd(mdss, INTF1 + INTF_AUTOREFRESH, "intf1 autorefresh");

	if (byte0 && esc0) {
		dsi = ml_io_map(DSI0_PHYS, DSI_SIZE);
		if (dsi != 0) {
			rd(dsi, DSI_HW_VERSION, "dsi0 hw version (v2.8 expected)");
			rd(dsi, DSI_CTRL, "dsi0 ctrl");
			rd(dsi, DSI_STATUS, "dsi0 status");
		}
	} else {
		printf("waffle-display: DSI0's clocks are off: its registers are not read\n");
	}

	/* half a second of counting: TE pulses give the panel's rate, frames the rate they are sent at */
	f0 = *(volatile uint32_t *)(mdss + INTF1 + INTF_FRAME_COUNT);
	t0 = *(volatile uint32_t *)(mdss + INTF1 + INTF_TEAR_COUNT);
	m0 = *(volatile uint32_t *)(mdss + INTF1 + INTF_MDP_FRAMES);
	a = mach_absolute_time();
	delay_for_interval(500, NSEC_PER_MSEC);
	f1 = *(volatile uint32_t *)(mdss + INTF1 + INTF_FRAME_COUNT);
	t1 = *(volatile uint32_t *)(mdss + INTF1 + INTF_TEAR_COUNT);
	m1 = *(volatile uint32_t *)(mdss + INTF1 + INTF_MDP_FRAMES);
	b = mach_absolute_time();
	absolutetime_to_nanoseconds(b - a, &ns);
	ns = ns ? ns : 1;
	printf("waffle-display: in %llu ms: INTF1 frame count %#x -> %#x, tear count %#x -> %#x, mdp frames %#x -> %#x\n",
	    ns / 1000000ull, f0, f1, t0, t1, m0, m1);
	printf("waffle-display: about %llu frames/s sent, TE about %llu per second (its low 16 bits count TE),"
	    " auto-refresh %s\n", (uint64_t)(f1 - f0) * 1000000000ull / ns,
	    (uint64_t)((t1 - t0) & 0xffff) * 1000000000ull / ns, (autorefresh & (1u << 31)) ? "on" : "off");
}
