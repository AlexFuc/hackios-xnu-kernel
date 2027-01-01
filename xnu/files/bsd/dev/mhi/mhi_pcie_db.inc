/* Offsets belong to this firmware boot. Only the wake doorbell may be rung in M2. */
#define IPCR_UL                 20u
#define IPCR_DL                 21u
#define WAKE_CHANNEL            127u
#define MHI_CRDB                0x70u

enum mhi_db { DB_UL, DB_DL, DB_ER0, DB_COUNT = DB_ER0 + EVENT_RINGS };
static struct {
	uint32_t offset[DB_COUNT], wake, bhi;
} db;

static bool
mhi_doorbells_init(uint32_t bhi)
{
	uint32_t ch = rd(bar + 0x18), er = rd(bar + 0x20);

	/* Validate before addition, including both halves of the last 64-bit doorbell. */
	if (ch < 0x100 || er < 0x100 || ((ch | er) & 7) != 0 ||
	    ch > BAR_MAP - 8 * CHANNELS || er > BAR_MAP - 8 * EVENT_RINGS ||
	    (ch < er + 8 * EVENT_RINGS && er < ch + 8 * CHANNELS)) {
		printf("pcie: invalid MHI doorbell offsets CHDBOFF=%#x ERDBOFF=%#x\n", ch, er);
		return false;
	}
	db.bhi = bhi;
	db.wake = ch + 8 * WAKE_CHANNEL;
	db.offset[DB_UL] = ch + 8 * IPCR_UL;
	db.offset[DB_DL] = ch + 8 * IPCR_DL;
	for (unsigned i = 0; i < EVENT_RINGS; i++) {
		db.offset[DB_ER0 + i] = er + 8 * i;
	}
	return true;
}

static void
doorbell(uint32_t reg, uint64_t value)
{
	__builtin_arm_dsb(0xf);
	wr(bar + reg + 4, (uint32_t)(value >> 32));
	wr(bar + reg, (uint32_t)value);
}
