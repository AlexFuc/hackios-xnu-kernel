/*
 * What mhi_pcie.c (the survey of PCIe root complex 0) shares with mhi_pcie_power.c (its power-up).
 */
#ifndef MHI_PCIE_PRIVATE_H
#define MHI_PCIE_PRIVATE_H

#include <mach/mach_types.h>
#include <stdbool.h>
#include <stdint.h>

/* the survey's mappings: parf 0x1c00000, phy 0x1c06000, dm_core 0x40000000 (DBI, ELBI at +0xf20, iATU at
 * +0x1000), the clock controller 0x100000 and the pin registers 0xf100000 */
struct mhi_pcie_windows {
	vm_offset_t parf, phy, dm_core, gcc, tlmm;
};

/* what step 7 (mhi_pcie_fw.c) takes from the survey: the controller's windows, with region 0 left on
 * the card's config space, and where BAR0 was assigned */
struct mhi_pcie_card {
	vm_offset_t parf, dm_core, conf;
	uint32_t bar0;
};

/*
 * What differs between the two phones that carry the WCN7850 on root complex 0: the K90 (annibale,
 * SM8750) and the OnePlus 12 (waffle, SM8650). The same card and the same controller family, but other
 * windows, pins, supplies, clock offsets and PHY layout (docs: D:\IOS-OnePlus12\WiFi蓝牙移植笔记.md for
 * waffle's sources). mhi_pcie_board() picks one by annibale_platform_is_waffle() on first use.
 */
struct mhi_pcie_supply {
	const char *name, *what;
	uint32_t mv, min_uv, max_uv;
	bool ldo;
};

struct mhi_pcie_board {
	const char *name;
	uint32_t dm_core;                       /* DBI; ELBI at +0xf20, iATU at +0x1000 */
	uint32_t conf;                          /* the window config accesses go through */
	uint32_t mem_base, mem_end;             /* inbound memory, cpu == pci */
	uint32_t msi;                           /* the MSI sink, outside BAR0 */
	uint32_t phy_status, phy_sw_reset, phy_start; /* QMP PCS: PCS_STATUS1 (PHYSTATUS bit 6), SW_RESET, START_CONTROL */
	unsigned pin_perst, pin_clkreq, pin_wake;
	int pin_bt_en;                          /* a TLMM pin; -1: the K90's PMIC GPIO */
	/* GCC halt registers (CBCR) */
	uint32_t cbcr_cfg_ahb, cbcr_slv_axi, cbcr_mstr_axi, cbcr_aux, cbcr_slv_q2a, cbcr_pipe, cbcr_rchng, cbcr_cnoc;
	uint32_t rcg_aux, rcg_rchng, pipe_mux;
	uint64_t tcsr_clkref;                   /* the TCSR word whose bit 0 is PCIE_0_CLKREF_EN */
	uint32_t gdsc_phy_vote;                 /* pcie_0_phy_gdsc's collapse bit at GCC 0x5214c: SM8750 2, SM8650 3 */
	bool rscc_vote;                         /* gcc_pcie_rscc_{cfg_ahb,xo} at 0x52010 bits 20, 21 (SM8750 only) */
	bool cesta_clkreq;                      /* PARF 0x2c48, the vendor's CESTA_CLKREQ_SEL (SM8750 only) */
	const struct mhi_pcie_supply *supplies;
	unsigned nsupplies;
	const char *const *pdc;                 /* the WLAN PDC messages for AOP */
	unsigned npdc;
	const uint16_t (*phy_seq)[2];
	unsigned nphy_seq;
};

const struct mhi_pcie_board *mhi_pcie_board(void);

int mhi_pcie_say(const char *format, ...) __printflike(1, 2);
void mhi_pcie_pause(const char *what);
bool mhi_pcie_power_up(const struct mhi_pcie_windows *windows, bool restart);
bool mhi_pcie_firmware(const struct mhi_pcie_card *card);
void mhi_pcie_note_driver(int error);              /* step 10's outcome, for the run's-end report */
void mhi_pcie_note_board(const char *name);        /* the board data the driver was given, likewise */
bool mhi_pcie_ipcr(void);
void *mhi_pcie_dma_alloc(uint64_t bytes, uint64_t *pa);
void mhi_pcie_wlfw(void);
void mhi_pcie_wake(void);
/* the card's sleep (mhi_pcie_sleep.inc): its registers past 0xfe0 are reached between mhi_pcie_awake() and _rest() */
bool mhi_pcie_awake(void);
bool mhi_pcie_link_active(void);
bool mhi_pcie_endpoint_ready(void);
void mhi_pcie_stop_dma(void);
void mhi_pcie_assert_perst(vm_offset_t base);
bool mhi_pcie_retrain(void);
int annibale_lx_recover(void);
bool mhi_pcie_restart(void);
bool mhi_pcie_radio_ready(void);
void mhi_pcie_rest(void);
void mhi_pcie_may_sleep(bool yes);                              /* the driver is up / goes down */
void mhi_pcie_sleep_end(void);                                  /* the run ends */
void annibale_bt_uart_park(vm_offset_t tlmm_base);
void annibale_bt_start(bool before_wlan_firmware);
bool mhi_pcie_reset_bt(void);
void annibale_bt_ios_early(void);
void annibale_bt_ios_ended(void);

/* step 10: the card for the Wi-Fi driver (annibale_lx.c), set up by mhi_pcie.c when pcie=10 starts it */
bool mhi_pcie_radio(void);                                      /* the driver runs on the card */
int mhi_pcie_radio_boot(void);                                  /* its firmware to mission mode, QRTR up: 0 or an errno */
void *mhi_pcie_radio_memory(uint64_t bytes, uint64_t *pa);      /* pages below 4 GB, the card's address = pa */
bool mhi_pcie_radio_registers(uint64_t *pa, uint64_t *size);    /* BAR0 */
const uint8_t *mhi_pcie_radio_file(const char *name, uint64_t *size);   /* by Linux's name for it */
uint32_t mhi_pcie_msi_status(unsigned g);                       /* RC0 DesignWare MSI status register */
int mhi_pcie_msi_report(char *text, unsigned size);             /* Read-only RC0 and GIC snapshot */
void mhi_pcie_msi_ack(unsigned g, uint32_t mask);                /* W1C clear MSI interrupt status */
void mhi_pcie_msi_target(uint64_t address);                     /* the card's MSIs from its next power-up; 0: the sink */

static inline uint32_t
mhi_pcie_rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
mhi_pcie_wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

#endif
