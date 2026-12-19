/*
 * test_fairplay_decrypt.c — Host unit tests for waffle_fairplay_decrypt.c:
 *   1. credential.bin load & XOR 0x30 unmask
 *   2. .sinf MP4/QT atom parsing (sinf -> frma/schm/schi -> user/key /iviv)
 *   3. AES-128-CBC 4 KiB page encryption/decryption roundtrip
 *   4. Thin arm64e Mach-O multi-page decryption & LC_ENCRYPTION_INFO_64.cryptid zeroing
 *   5. FAT Mach-O multi-slice decryption & cryptid zeroing
 */

#include "waffle_fairplay_decrypt.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;         p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static size_t build_test_sinf(uint8_t *buf)
{
	/* Build schi children: user (12B) + key  (28B) + iviv (24B) = 64B */
	uint8_t schi[8 + 64];
	put_be32(schi, sizeof(schi));
	memcpy(schi + 4, "schi", 4);

	size_t o = 8;
	/* user atom */
	put_be32(schi + o, 12); memcpy(schi + o + 4, "user", 4);
	put_be32(schi + o + 8, 0x12345678u); o += 12;
	/* key  atom */
	put_be32(schi + o, 28); memcpy(schi + o + 4, "key ", 4);
	put_be32(schi + o + 8, 0x00000001u);
	for (unsigned i = 0; i < 16; i++) schi[o + 12 + i] = (uint8_t)(0xa0u + i);
	o += 28;
	/* iviv atom */
	put_be32(schi + o, 24); memcpy(schi + o + 4, "iviv", 4);
	for (unsigned i = 0; i < 16; i++) schi[o + 8 + i] = (uint8_t)(0x50u + i);
	o += 24;
	assert(o == sizeof(schi));

	/* Top-level sinf: frma (12B) + schm (12B) + schi (72B) = 96B body, 104B total */
	size_t total = 8 + 12 + 12 + sizeof(schi);
	put_be32(buf, (uint32_t)total);
	memcpy(buf + 4, "sinf", 4);
	size_t p = 8;
	put_be32(buf + p, 12); memcpy(buf + p + 4, "frma", 4); memcpy(buf + p + 8, "mp4a", 4); p += 12;
	put_be32(buf + p, 12); memcpy(buf + p + 4, "schm", 4); memcpy(buf + p + 8, "itun", 4); p += 12;
	memcpy(buf + p, schi, sizeof(schi)); p += sizeof(schi);
	assert(p == total);
	return total;
}

static void build_encrypted_thin_macho(
	uint8_t *buf, size_t total_len,
	uint32_t cryptoff, uint32_t cryptsize,
	const uint8_t cred_key[16], const waffle_sinf_info_t *sinf,
	const uint8_t *plain)
{
	memset(buf, 0, total_len);
	/* mach_header_64 */
	put_le32(buf + 0, 0xfeedfacfu);   /* MH_MAGIC_64 */
	put_le32(buf + 4, 0x0100000cu);   /* CPU_TYPE_ARM64 */
	put_le32(buf + 8, 2u);            /* CPU_SUBTYPE_ARM64E */
	put_le32(buf + 12, 2u);           /* MH_EXECUTE */
	put_le32(buf + 16, 1u);           /* ncmds */
	put_le32(buf + 20, 24u);          /* sizeofcmds */
	/* LC_ENCRYPTION_INFO_64 */
	put_le32(buf + 32, 0x2cu);
	put_le32(buf + 36, 24u);
	put_le32(buf + 40, cryptoff);
	put_le32(buf + 44, cryptsize);
	put_le32(buf + 48, 1u);           /* cryptid = 1 */
	put_le32(buf + 52, 0u);

	/* Encrypt 4 KiB pages into buf + cryptoff */
	uint32_t pos = 0, page_idx = 0;
	while (pos < cryptsize) {
		uint32_t chunk = cryptsize - pos;
		if (chunk > WAFFLE_FP_PAGE_SIZE) chunk = WAFFLE_FP_PAGE_SIZE;
		uint8_t pkey[16], piv[16];
		waffle_fairplay_derive_page_key_iv(cred_key, sinf, page_idx, pkey, piv);
		assert(waffle_aes128_cbc_encrypt(pkey, piv, plain + pos, buf + cryptoff + pos, chunk) == WAFFLE_FP_OK);
		pos += chunk;
		page_idx++;
	}
}

int main(void)
{
	/* 1. Test .sinf parsing */
	uint8_t sinf_raw[128];
	size_t sinf_len = build_test_sinf(sinf_raw);
	waffle_sinf_info_t sinf;
	assert(waffle_fairplay_parse_sinf(sinf_raw, sinf_len, &sinf) == WAFFLE_FP_OK);
	assert(sinf.has_frma && sinf.has_schm && sinf.has_user && sinf.has_key && sinf.has_iv);
	assert(sinf.user_id == 0x12345678u);
	assert(sinf.key_id == 1u);
	assert(sinf.key_material[0] == 0xa0u && sinf.key_material[15] == 0xafu);
	assert(sinf.iv_seed[0] == 0x50u && sinf.iv_seed[15] == 0x5fu);

	/* 2. Test credential load (XOR 0x30 unmask) */
	const char *cred_path = "/tmp/test_waffle_cred.bin";
	uint8_t raw_cred[16], cred_key[16];
	for (unsigned i = 0; i < 16; i++) raw_cred[i] = (uint8_t)((0x11u + i) ^ 0x30u);
	FILE *cf = fopen(cred_path, "wb");
	assert(cf != NULL);
	assert(fwrite(raw_cred, 1, 16, cf) == 16);
	fclose(cf);
	assert(waffle_fairplay_load_credential(cred_path, cred_key) == WAFFLE_FP_OK);
	for (unsigned i = 0; i < 16; i++) assert(cred_key[i] == (uint8_t)(0x11u + i));

	/* 3. Test thin arm64e Mach-O (2 encrypted 4 KiB pages) */
	const uint32_t cryptoff = 4096u;
	const uint32_t cryptsize = 2u * WAFFLE_FP_PAGE_SIZE;
	const size_t thin_len = cryptoff + cryptsize;
	uint8_t *plain = (uint8_t *)malloc(cryptsize);
	uint8_t *thin = (uint8_t *)malloc(thin_len);
	assert(plain && thin);
	for (uint32_t i = 0; i < cryptsize; i++) plain[i] = (uint8_t)((i * 37u + 13u) & 0xffu);

	build_encrypted_thin_macho(thin, thin_len, cryptoff, cryptsize, cred_key, &sinf, plain);
	assert(memcmp(thin + cryptoff, plain, cryptsize) != 0);
	assert(get_le32(thin + 48) == 1u);

	uint32_t pages = 0;
	assert(waffle_fairplay_decrypt_macho_buf(thin, thin_len, cred_key, &sinf, &pages) == WAFFLE_FP_OK);
	assert(pages == 2u);
	assert(get_le32(thin + 48) == 0u); /* cryptid zeroed */
	assert(memcmp(thin + cryptoff, plain, cryptsize) == 0);

	/* Idempotency: second pass sees cryptid == 0 and decrypts 0 pages */
	assert(waffle_fairplay_decrypt_macho_buf(thin, thin_len, cred_key, &sinf, &pages) == WAFFLE_FP_OK);
	assert(pages == 0u);
	assert(memcmp(thin + cryptoff, plain, cryptsize) == 0);

	/* 4. Test FAT Mach-O (1 arm64e slice at offset 4096) */
	const size_t fat_len = 4096u + thin_len;
	uint8_t *fat = (uint8_t *)calloc(1, fat_len);
	assert(fat != NULL);
	put_be32(fat + 0, 0xcafebabeu); /* FAT_MAGIC */
	put_be32(fat + 4, 1u);          /* nfat_arch */
	put_be32(fat + 8, 0x0100000cu); /* cputype */
	put_be32(fat + 12, 2u);         /* cpusubtype */
	put_be32(fat + 16, 4096u);      /* offset */
	put_be32(fat + 20, (uint32_t)thin_len); /* size */
	put_be32(fat + 24, 12u);        /* align */
	build_encrypted_thin_macho(fat + 4096u, thin_len, cryptoff, cryptsize, cred_key, &sinf, plain);
	assert(get_le32(fat + 4096u + 48) == 1u);

	assert(waffle_fairplay_decrypt_macho_buf(fat, fat_len, cred_key, &sinf, &pages) == WAFFLE_FP_OK);
	assert(pages == 2u);
	assert(get_le32(fat + 4096u + 48) == 0u);
	assert(memcmp(fat + 4096u + cryptoff, plain, cryptsize) == 0);

	free(fat);
	free(thin);
	free(plain);
	remove(cred_path);

	printf("ALL FAIRPLAY DECRYPT TESTS PASSED (.sinf, cred XOR, thin/FAT 4KiB AES-128-CBC, cryptid=0)\n");
	return 0;
}
