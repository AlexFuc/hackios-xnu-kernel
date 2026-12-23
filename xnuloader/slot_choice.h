/*
 * Which boot partition holds this loader, decided from what the two boot partitions contain.
 *
 * The GPT active bit cannot answer it: LK's "fastboot boot" runs the loader from RAM while the
 * active slot is still Android's, and a loader that took the active slot for its own would flash
 * and maintain Android's boot partition. So the slots are told apart by their images:
 *   - header v1 (K90 / reseal-loader-img.py / mkxnuimg.py): kernel at page_size is a gzip stream;
 *     K90 Android boot images are header v4 with an uncompressed kernel.
 *   - header v4 (OnePlus 12 / waffle dual-boot / mkwaffle_p1img.py --dualboot): fixed page size
 *     4096, gzip kernel stream, AND an explicit "xnuloader=waffle" token in the v4 header cmdline
 *     (offsets 44..1579, 1536 bytes). Requiring the explicit marker guarantees zero false positives
 *     on stock ColorOS boot_b images even when ColorOS also uses header v4 with a gzipped kernel.
 *
 * Pure functions with no loader state, so test_slot_choice.c / test_boot_safety.py build them on
 * the host.
 */
#ifndef SLOT_CHOICE_H
#define SLOT_CHOICE_H

/* how much of a boot partition boot_image_is_loader needs: the header and the kernel's first bytes */
#define SLOT_HEAD_BYTES 8192u

/* Android boot image header v4 constants (system/tools/mkbootimg/include/bootimg/bootimg.h) */
#define SLOT_BOOT_V4_PAGE_SIZE      4096u
#define SLOT_BOOT_V4_CMDLINE_OFF    44u
#define SLOT_BOOT_V4_CMDLINE_LEN    1536u
#define SLOT_BOOT_V4_LOADER_MARKER  "xnuloader=waffle"
#define SLOT_BOOT_V4_MARKER_LEN     16u

static int
boot_v4_has_loader_marker(const uint8_t *cmdline, uint32_t max_len)
{
	/* NUL-terminated ASCII token scan: matches exact whitespace-delimited token only. */
	uint32_t i = 0;
	while (i < max_len && cmdline[i] != 0) {
		while (i < max_len && cmdline[i] == ' ') {
			i++;
		}
		if (i >= max_len || cmdline[i] == 0) {
			break;
		}
		uint32_t start = i;
		while (i < max_len && cmdline[i] != 0 && cmdline[i] != ' ') {
			i++;
		}
		if (i - start == SLOT_BOOT_V4_MARKER_LEN &&
		    memcmp(cmdline + start, SLOT_BOOT_V4_LOADER_MARKER, SLOT_BOOT_V4_MARKER_LEN) == 0) {
			return 1;
		}
	}
	return 0;
}

static int
boot_image_is_loader(const uint8_t *head, uint64_t len)
{
	if (len < 48 || memcmp(head, "ANDROID!", 8) != 0) {
		return 0;
	}
	uint32_t page = *(const uint32_t *)(head + 36);
	uint32_t version = *(const uint32_t *)(head + 40);
	if (version == 1) {
		if (page < 2048 || page + 2 > len) {
			return 0;
		}
		return head[page] == 0x1f && head[page + 1] == 0x8b;
	}
	if (version == 4) {
		if (len < SLOT_BOOT_V4_PAGE_SIZE + 2) {
			return 0;
		}
		if (head[SLOT_BOOT_V4_PAGE_SIZE] != 0x1f || head[SLOT_BOOT_V4_PAGE_SIZE + 1] != 0x8b) {
			return 0;
		}
		return boot_v4_has_loader_marker(head + SLOT_BOOT_V4_CMDLINE_OFF, SLOT_BOOT_V4_CMDLINE_LEN);
	}
	return 0;
}

/*
 * Exactly one boot partition holding the loader names both slots: the loader's, and Android's as
 * the other one. Otherwise both stay 0 and nothing may touch the slots: with neither (started from
 * RAM) the active slot is Android's and a plain reboot reaches it; with both there is no Android.
 */
static void
slot_choose(int loader_in_a, int loader_in_b, char *loader, char *android)
{
	if (loader_in_a && !loader_in_b) {
		*loader = 'a';
		*android = 'b';
	} else if (loader_in_b && !loader_in_a) {
		*loader = 'b';
		*android = 'a';
	} else {
		*loader = 0;
		*android = 0;
	}
}

#endif
