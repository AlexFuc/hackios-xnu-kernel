/*
 * waffle_fairplay_decrypt.h — Pure-C FairPlay 4 KiB page decryptor & Mach-O
 * LC_ENCRYPTION_INFO_64 (0x2C) cryptid zeroer for OnePlus 12 (waffle) iOS 26.
 *
 * Self-contained, zero external crypto dependencies (FIPS 197 AES-128-CBC +
 * SHA-256). Supports both thin arm64/arm64e and FAT Mach-O binaries.
 */

#ifndef WAFFLE_FAIRPLAY_DECRYPT_H
#define WAFFLE_FAIRPLAY_DECRYPT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WAFFLE_FP_CRED_LEN      16u
#define WAFFLE_FP_PAGE_SIZE     4096u
#define WAFFLE_FP_KEY_LEN       16u
#define WAFFLE_FP_IV_LEN        16u

/* Parsed .sinf (FairPlay authorization atom) metadata */
typedef struct {
	uint32_t user_id;
	uint32_t key_id;
	uint8_t  key_material[16];
	uint8_t  iv_seed[16];
	uint8_t  has_frma;
	uint8_t  has_schm;
	uint8_t  has_user;
	uint8_t  has_key;
	uint8_t  has_iv;
} waffle_sinf_info_t;

/* Return codes */
enum {
	WAFFLE_FP_OK            = 0,
	WAFFLE_FP_ERR_ARG       = -1,
	WAFFLE_FP_ERR_IO        = -2,
	WAFFLE_FP_ERR_FORMAT    = -3,
	WAFFLE_FP_ERR_NO_CRYPT  = -4,
	WAFFLE_FP_ERR_RANGE     = -5,
};

/*
 * Load 16-byte user credential.bin and unmask (modelKey XOR 0x30).
 */
int waffle_fairplay_load_credential(const char *cred_path, uint8_t out_key[WAFFLE_FP_CRED_LEN]);

/*
 * Parse a raw .sinf buffer (MP4/QT big-endian atom tree: sinf -> frma/schm/schi -> user/key /iviv).
 */
int waffle_fairplay_parse_sinf(const uint8_t *buf, size_t len, waffle_sinf_info_t *out);

/*
 * Derive per-page AES-128-CBC key and IV for a 4 KiB page index from the
 * unmasked 16-byte credential key and parsed .sinf metadata.
 */
void waffle_fairplay_derive_page_key_iv(
	const uint8_t cred_key[WAFFLE_FP_CRED_LEN],
	const waffle_sinf_info_t *sinf,
	uint32_t page_index,
	uint8_t out_key[WAFFLE_FP_KEY_LEN],
	uint8_t out_iv[WAFFLE_FP_IV_LEN]);

/*
 * Pure-C AES-128-CBC encrypt / decrypt helpers (length must be a multiple of 16).
 */
int waffle_aes128_cbc_encrypt(
	const uint8_t key[16], const uint8_t iv[16],
	const uint8_t *in, uint8_t *out, size_t len);

int waffle_aes128_cbc_decrypt(
	const uint8_t key[16], const uint8_t iv[16],
	const uint8_t *in, uint8_t *out, size_t len);

/*
 * Decrypt encrypted 4 KiB pages in-place and zero LC_ENCRYPTION_INFO_64.cryptid
 * on a thin or FAT arm64/arm64e Mach-O buffer in memory.
 * Returns WAFFLE_FP_OK on success (including if slices were already unencrypted),
 * or a negative WAFFLE_FP_ERR_* code on error.
 * If out_pages_decrypted != NULL, writes total 4 KiB pages decrypted across slices.
 */
int waffle_fairplay_decrypt_macho_buf(
	uint8_t *macho_buf, size_t macho_len,
	const uint8_t cred_key[WAFFLE_FP_CRED_LEN],
	const waffle_sinf_info_t *sinf,
	uint32_t *out_pages_decrypted);

/*
 * Decrypt a Mach-O file on disk in-place using cred_path and sinf_path.
 */
int waffle_fairplay_decrypt_macho_file(
	const char *macho_path,
	const char *cred_path,
	const char *sinf_path,
	uint32_t *out_pages_decrypted);

/*
 * High-level bundle helper called by installd hook (waffle_appstore_hook.m):
 * Locates SC_Info/<AppName>.sinf inside bundle_path and decrypts the main
 * executable (and any encrypted Mach-O binaries in Frameworks/ or PlugIns/).
 */
int waffle_fairplay_decrypt_bundle(
	const char *bundle_path,
	const char *cred_path);

#ifdef __cplusplus
}
#endif

#endif /* WAFFLE_FAIRPLAY_DECRYPT_H */
