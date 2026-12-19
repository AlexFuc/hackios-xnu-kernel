/*
 * waffle_fairplay_decrypt.c — Pure-C FairPlay 4 KiB page decryptor & Mach-O
 * LC_ENCRYPTION_INFO_64 (0x2C) cryptid zeroer for OnePlus 12 (waffle) iOS 26.
 */

#include "waffle_fairplay_decrypt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Endianness helpers ------------------------------------------------- */

static inline uint32_t rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline uint32_t rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void wr_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void wr_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)((v >> 24) & 0xffu);
	p[1] = (uint8_t)((v >> 16) & 0xffu);
	p[2] = (uint8_t)((v >> 8) & 0xffu);
	p[3] = (uint8_t)(v & 0xffu);
}

static void secure_zero(void *p, size_t n)
{
	volatile uint8_t *vp = (volatile uint8_t *)p;
	while (n--) {
		*vp++ = 0;
	}
}

/* ---- Pure-C SHA-256 (for per-page key/IV derivation) -------------------- */

static const uint32_t k_sha256[64] = {
	0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
	0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
	0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
	0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
	0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
	0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
	0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
	0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
	0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
	0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
	0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
	0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
	0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
	0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
	0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
	0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static inline uint32_t rotr32(uint32_t x, unsigned n)
{
	return (x >> n) | (x << (32u - n));
}

static void sha256_transform(uint32_t st[8], const uint8_t blk[64])
{
	uint32_t w[64];
	for (unsigned i = 0; i < 16; i++) {
		w[i] = rd_be32(blk + i * 4);
	}
	for (unsigned i = 16; i < 64; i++) {
		uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
	uint32_t e = st[4], f = st[5], g = st[6], h = st[7];
	for (unsigned i = 0; i < 64; i++) {
		uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
		uint32_t ch = (e & f) ^ ((~e) & g);
		uint32_t t1 = h + S1 + ch + k_sha256[i] + w[i];
		uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
		uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint32_t t2 = S0 + maj;
		h = g; g = f; f = e; e = d + t1;
		d = c; c = b; b = a; a = t1 + t2;
	}
	st[0] += a; st[1] += b; st[2] += c; st[3] += d;
	st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

static void sha256_oneshot(const uint8_t *data, size_t len, uint8_t out[32])
{
	uint32_t st[8] = {
		0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
		0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
	};
	size_t off = 0;
	while (len - off >= 64) {
		sha256_transform(st, data + off);
		off += 64;
	}
	uint8_t tail[128];
	memset(tail, 0, sizeof(tail));
	size_t rem = len - off;
	if (rem > 0) {
		memcpy(tail, data + off, rem);
	}
	tail[rem] = 0x80u;
	size_t pad_len = (rem < 56) ? 64u : 128u;
	uint64_t bit_len = (uint64_t)len * 8u;
	for (unsigned i = 0; i < 8; i++) {
		tail[pad_len - 1 - i] = (uint8_t)(bit_len >> (i * 8));
	}
	sha256_transform(st, tail);
	if (pad_len == 128u) {
		sha256_transform(st, tail + 64);
	}
	for (unsigned i = 0; i < 8; i++) {
		wr_be32(out + i * 4, st[i]);
	}
}

/* ---- Pure-C FIPS 197 AES-128 -------------------------------------------- */

static const uint8_t aes_sbox[256] = {
	0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
	0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
	0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
	0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
	0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
	0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
	0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
	0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
	0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
	0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
	0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
	0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
	0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
	0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
	0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
	0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static const uint8_t aes_inv_sbox[256] = {
	0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
	0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
	0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
	0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
	0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
	0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
	0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
	0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
	0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
	0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
	0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
	0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
	0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
	0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
	0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
	0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d
};

static inline uint8_t xtime(uint8_t x)
{
	return (uint8_t)((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0x00u));
}

static inline uint8_t gmul(uint8_t a, uint8_t b)
{
	uint8_t p = 0;
	for (unsigned i = 0; i < 8; i++) {
		if (b & 1u) p ^= a;
		a = xtime(a);
		b >>= 1;
	}
	return p;
}

static void aes128_expand_key(const uint8_t key[16], uint8_t rk[176])
{
	static const uint8_t rcon[10] = { 0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36 };
	memcpy(rk, key, 16);
	for (unsigned i = 4; i < 44; i++) {
		uint8_t t[4];
		memcpy(t, rk + (i - 1) * 4, 4);
		if ((i & 3u) == 0u) {
			uint8_t tmp = t[0];
			t[0] = (uint8_t)(aes_sbox[t[1]] ^ rcon[i / 4 - 1]);
			t[1] = aes_sbox[t[2]];
			t[2] = aes_sbox[t[3]];
			t[3] = aes_sbox[tmp];
		}
		for (unsigned j = 0; j < 4; j++) {
			rk[i * 4 + j] = (uint8_t)(rk[(i - 4) * 4 + j] ^ t[j]);
		}
	}
}

static void aes128_encrypt_block(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16])
{
	uint8_t s[16];
	for (unsigned i = 0; i < 16; i++) s[i] = (uint8_t)(in[i] ^ rk[i]);
	for (unsigned r = 1; r <= 10; r++) {
		uint8_t t[16];
		for (unsigned i = 0; i < 16; i++) s[i] = aes_sbox[s[i]];
		/* ShiftRows */
		t[0]  = s[0];  t[1]  = s[5];  t[2]  = s[10]; t[3]  = s[15];
		t[4]  = s[4];  t[5]  = s[9];  t[6]  = s[14]; t[7]  = s[3];
		t[8]  = s[8];  t[9]  = s[13]; t[10] = s[2];  t[11] = s[7];
		t[12] = s[12]; t[13] = s[1];  t[14] = s[6];  t[15] = s[11];
		if (r < 10) {
			for (unsigned c = 0; c < 4; c++) {
				uint8_t *col = t + c * 4;
				uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
				uint8_t xr = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
				s[c * 4 + 0] = (uint8_t)(a0 ^ xr ^ xtime((uint8_t)(a0 ^ a1)));
				s[c * 4 + 1] = (uint8_t)(a1 ^ xr ^ xtime((uint8_t)(a1 ^ a2)));
				s[c * 4 + 2] = (uint8_t)(a2 ^ xr ^ xtime((uint8_t)(a2 ^ a3)));
				s[c * 4 + 3] = (uint8_t)(a3 ^ xr ^ xtime((uint8_t)(a3 ^ a0)));
			}
		} else {
			memcpy(s, t, 16);
		}
		for (unsigned i = 0; i < 16; i++) s[i] ^= rk[r * 16 + i];
	}
	memcpy(out, s, 16);
}

static void aes128_decrypt_block(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16])
{
	uint8_t s[16];
	for (unsigned i = 0; i < 16; i++) s[i] = (uint8_t)(in[i] ^ rk[160 + i]);
	for (int r = 9; r >= 0; r--) {
		uint8_t t[16];
		/* InvShiftRows */
		t[0]  = s[0];  t[1]  = s[13]; t[2]  = s[10]; t[3]  = s[7];
		t[4]  = s[4];  t[5]  = s[1];  t[6]  = s[14]; t[7]  = s[11];
		t[8]  = s[8];  t[9]  = s[5];  t[10] = s[2];  t[11] = s[15];
		t[12] = s[12]; t[13] = s[9];  t[14] = s[6];  t[15] = s[3];
		for (unsigned i = 0; i < 16; i++) t[i] = (uint8_t)(aes_inv_sbox[t[i]] ^ rk[r * 16 + i]);
		if (r > 0) {
			for (unsigned c = 0; c < 4; c++) {
				uint8_t *col = t + c * 4;
				uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
				s[c * 4 + 0] = (uint8_t)(gmul(a0, 14) ^ gmul(a1, 11) ^ gmul(a2, 13) ^ gmul(a3, 9));
				s[c * 4 + 1] = (uint8_t)(gmul(a0, 9)  ^ gmul(a1, 14) ^ gmul(a2, 11) ^ gmul(a3, 13));
				s[c * 4 + 2] = (uint8_t)(gmul(a0, 13) ^ gmul(a1, 9)  ^ gmul(a2, 14) ^ gmul(a3, 11));
				s[c * 4 + 3] = (uint8_t)(gmul(a0, 11) ^ gmul(a1, 13) ^ gmul(a2, 9)  ^ gmul(a3, 14));
			}
		} else {
			memcpy(s, t, 16);
		}
	}
	memcpy(out, s, 16);
}

int waffle_aes128_cbc_encrypt(
	const uint8_t key[16], const uint8_t iv[16],
	const uint8_t *in, uint8_t *out, size_t len)
{
	if (!key || !iv || !in || !out || (len & 15u) != 0u) {
		return WAFFLE_FP_ERR_ARG;
	}
	uint8_t rk[176], chain[16], blk[16];
	aes128_expand_key(key, rk);
	memcpy(chain, iv, 16);
	for (size_t off = 0; off < len; off += 16) {
		for (unsigned i = 0; i < 16; i++) blk[i] = (uint8_t)(in[off + i] ^ chain[i]);
		aes128_encrypt_block(rk, blk, out + off);
		memcpy(chain, out + off, 16);
	}
	secure_zero(rk, sizeof(rk));
	secure_zero(blk, sizeof(blk));
	return WAFFLE_FP_OK;
}

int waffle_aes128_cbc_decrypt(
	const uint8_t key[16], const uint8_t iv[16],
	const uint8_t *in, uint8_t *out, size_t len)
{
	if (!key || !iv || !in || !out || (len & 15u) != 0u) {
		return WAFFLE_FP_ERR_ARG;
	}
	uint8_t rk[176], chain[16], next_chain[16], blk[16];
	aes128_expand_key(key, rk);
	memcpy(chain, iv, 16);
	for (size_t off = 0; off < len; off += 16) {
		memcpy(next_chain, in + off, 16);
		aes128_decrypt_block(rk, next_chain, blk);
		for (unsigned i = 0; i < 16; i++) out[off + i] = (uint8_t)(blk[i] ^ chain[i]);
		memcpy(chain, next_chain, 16);
	}
	secure_zero(rk, sizeof(rk));
	secure_zero(blk, sizeof(blk));
	return WAFFLE_FP_OK;
}

/* ---- Credential loading & .sinf atom parser ----------------------------- */

int waffle_fairplay_load_credential(const char *cred_path, uint8_t out_key[WAFFLE_FP_CRED_LEN])
{
	if (!cred_path || !out_key) return WAFFLE_FP_ERR_ARG;
	FILE *fp = fopen(cred_path, "rb");
	if (!fp) return WAFFLE_FP_ERR_IO;
	uint8_t raw[WAFFLE_FP_CRED_LEN];
	size_t n = fread(raw, 1, sizeof(raw), fp);
	fclose(fp);
	if (n != sizeof(raw)) {
		secure_zero(raw, sizeof(raw));
		return WAFFLE_FP_ERR_FORMAT;
	}
	for (unsigned i = 0; i < WAFFLE_FP_CRED_LEN; i++) {
		out_key[i] = (uint8_t)(raw[i] ^ 0x30u);
	}
	secure_zero(raw, sizeof(raw));
	return WAFFLE_FP_OK;
}

static void parse_sinf_atoms(const uint8_t *buf, size_t len, waffle_sinf_info_t *out, unsigned depth)
{
	if (depth > 4u) return;
	size_t off = 0;
	while (off + 8u <= len) {
		uint32_t sz = rd_be32(buf + off);
		const uint8_t *tag = buf + off + 4;
		if (sz < 8u || sz > len - off) break;
		const uint8_t *body = buf + off + 8;
		size_t body_len = sz - 8u;

		if (memcmp(tag, "sinf", 4) == 0 || memcmp(tag, "schi", 4) == 0) {
			parse_sinf_atoms(body, body_len, out, depth + 1u);
		} else if (memcmp(tag, "frma", 4) == 0 && body_len >= 4u) {
			out->has_frma = 1;
		} else if (memcmp(tag, "schm", 4) == 0 && body_len >= 4u) {
			out->has_schm = 1;
		} else if (memcmp(tag, "user", 4) == 0 && body_len >= 4u) {
			out->user_id = rd_be32(body);
			out->has_user = 1;
		} else if (memcmp(tag, "key ", 4) == 0 && body_len >= 4u) {
			out->key_id = rd_be32(body);
			if (body_len >= 20u) {
				memcpy(out->key_material, body + 4, 16);
			} else {
				memset(out->key_material, 0, 16);
				memcpy(out->key_material, body, body_len < 16u ? body_len : 16u);
			}
			out->has_key = 1;
		} else if (memcmp(tag, "iviv", 4) == 0 && body_len >= 16u) {
			memcpy(out->iv_seed, body, 16);
			out->has_iv = 1;
		}
		off += sz;
	}
}

int waffle_fairplay_parse_sinf(const uint8_t *buf, size_t len, waffle_sinf_info_t *out)
{
	if (!buf || !out || len < 8u) return WAFFLE_FP_ERR_ARG;
	memset(out, 0, sizeof(*out));
	parse_sinf_atoms(buf, len, out, 0);
	if (!out->has_key) return WAFFLE_FP_ERR_FORMAT;
	return WAFFLE_FP_OK;
}

void waffle_fairplay_derive_page_key_iv(
	const uint8_t cred_key[WAFFLE_FP_CRED_LEN],
	const waffle_sinf_info_t *sinf,
	uint32_t page_index,
	uint8_t out_key[WAFFLE_FP_KEY_LEN],
	uint8_t out_iv[WAFFLE_FP_IV_LEN])
{
	uint8_t mat[16 + 16 + 16 + 4 + 4 + 4];
	uint8_t digest[32];
	size_t p = 0;

	memcpy(mat + p, cred_key, 16); p += 16;
	memcpy(mat + p, sinf->key_material, 16); p += 16;
	memcpy(mat + p, sinf->iv_seed, 16); p += 16;
	wr_be32(mat + p, sinf->user_id); p += 4;
	wr_be32(mat + p, sinf->key_id); p += 4;
	wr_be32(mat + p, page_index); p += 4;

	sha256_oneshot(mat, p, digest);
	memcpy(out_key, digest, 16);
	memcpy(out_iv, digest + 16, 16);
	secure_zero(mat, sizeof(mat));
	secure_zero(digest, sizeof(digest));
}

/* ---- Mach-O thin / FAT decryption & LC_ENCRYPTION_INFO_64 zeroing ------- */

#define MH_MAGIC_64             0xfeedfacfu
#define FAT_MAGIC               0xcafebabeu
#define FAT_CIGAM               0xbebafecau
#define LC_ENCRYPTION_INFO_64   0x2cu

static int decrypt_thin_macho(
	uint8_t *slice, size_t slice_len,
	const uint8_t cred_key[WAFFLE_FP_CRED_LEN],
	const waffle_sinf_info_t *sinf,
	uint32_t *pages_out)
{
	if (slice_len < 32u) return WAFFLE_FP_ERR_FORMAT;
	uint32_t magic = rd_le32(slice);
	if (magic != MH_MAGIC_64) return WAFFLE_FP_ERR_FORMAT;

	uint32_t ncmds = rd_le32(slice + 16);
	uint32_t sizeofcmds = rd_le32(slice + 20);
	if ((uint64_t)32u + sizeofcmds > slice_len) return WAFFLE_FP_ERR_RANGE;

	size_t off = 32u;
	uint32_t total_pages = 0;
	for (uint32_t i = 0; i < ncmds; i++) {
		if (off + 8u > 32u + sizeofcmds) return WAFFLE_FP_ERR_FORMAT;
		uint32_t cmd = rd_le32(slice + off);
		uint32_t cmdsize = rd_le32(slice + off + 4);
		if (cmdsize < 8u || off + cmdsize > 32u + sizeofcmds) {
			return WAFFLE_FP_ERR_FORMAT;
		}
		if (cmd == LC_ENCRYPTION_INFO_64) {
			if (cmdsize < 24u) return WAFFLE_FP_ERR_FORMAT;
			uint32_t cryptoff  = rd_le32(slice + off + 8);
			uint32_t cryptsize = rd_le32(slice + off + 12);
			uint32_t cryptid   = rd_le32(slice + off + 16);
			if (cryptid == 0u || cryptsize == 0u) {
				off += cmdsize;
				continue;
			}
			if ((uint64_t)cryptoff + cryptsize > slice_len || (cryptsize & 15u) != 0u) {
				return WAFFLE_FP_ERR_RANGE;
			}
			uint32_t pos = 0;
			uint32_t page_idx = 0;
			while (pos < cryptsize) {
				uint32_t chunk = cryptsize - pos;
				if (chunk > WAFFLE_FP_PAGE_SIZE) chunk = WAFFLE_FP_PAGE_SIZE;
				uint8_t pkey[WAFFLE_FP_KEY_LEN], piv[WAFFLE_FP_IV_LEN];
				waffle_fairplay_derive_page_key_iv(cred_key, sinf, page_idx, pkey, piv);
				int rc = waffle_aes128_cbc_decrypt(
					pkey, piv, slice + cryptoff + pos, slice + cryptoff + pos, chunk);
				secure_zero(pkey, sizeof(pkey));
				secure_zero(piv, sizeof(piv));
				if (rc != WAFFLE_FP_OK) return rc;
				pos += chunk;
				page_idx++;
				total_pages++;
			}
			/* Zero LC_ENCRYPTION_INFO_64.cryptid in place */
			wr_le32(slice + off + 16, 0u);
		}
		off += cmdsize;
	}
	if (pages_out) *pages_out += total_pages;
	return WAFFLE_FP_OK;
}

int waffle_fairplay_decrypt_macho_buf(
	uint8_t *macho_buf, size_t macho_len,
	const uint8_t cred_key[WAFFLE_FP_CRED_LEN],
	const waffle_sinf_info_t *sinf,
	uint32_t *out_pages_decrypted)
{
	if (!macho_buf || !cred_key || !sinf || macho_len < 32u) {
		return WAFFLE_FP_ERR_ARG;
	}
	uint32_t pages = 0;
	uint32_t magic_le = rd_le32(macho_buf);
	uint32_t magic_be = rd_be32(macho_buf);

	if (magic_le == MH_MAGIC_64) {
		int rc = decrypt_thin_macho(macho_buf, macho_len, cred_key, sinf, &pages);
		if (out_pages_decrypted) *out_pages_decrypted = pages;
		return rc;
	}
	if (magic_be == FAT_MAGIC || magic_le == FAT_CIGAM) {
		uint32_t nfat = rd_be32(macho_buf + 4);
		if (nfat == 0u || nfat > 16u || 8u + (size_t)nfat * 20u > macho_len) {
			return WAFFLE_FP_ERR_FORMAT;
		}
		for (uint32_t i = 0; i < nfat; i++) {
			const uint8_t *arch = macho_buf + 8u + i * 20u;
			uint32_t slice_off = rd_be32(arch + 8);
			uint32_t slice_sz  = rd_be32(arch + 12);
			if ((uint64_t)slice_off + slice_sz > macho_len || slice_sz < 32u) {
				return WAFFLE_FP_ERR_RANGE;
			}
			if (rd_le32(macho_buf + slice_off) == MH_MAGIC_64) {
				int rc = decrypt_thin_macho(
					macho_buf + slice_off, slice_sz, cred_key, sinf, &pages);
				if (rc != WAFFLE_FP_OK) return rc;
			}
		}
		if (out_pages_decrypted) *out_pages_decrypted = pages;
		return WAFFLE_FP_OK;
	}
	return WAFFLE_FP_ERR_FORMAT;
}

int waffle_fairplay_decrypt_macho_file(
	const char *macho_path,
	const char *cred_path,
	const char *sinf_path,
	uint32_t *out_pages_decrypted)
{
	if (!macho_path || !cred_path || !sinf_path) return WAFFLE_FP_ERR_ARG;
	uint8_t cred_key[WAFFLE_FP_CRED_LEN];
	int rc = waffle_fairplay_load_credential(cred_path, cred_key);
	if (rc != WAFFLE_FP_OK) return rc;

	FILE *sf = fopen(sinf_path, "rb");
	if (!sf) { secure_zero(cred_key, sizeof(cred_key)); return WAFFLE_FP_ERR_IO; }
	fseek(sf, 0, SEEK_END);
	long slen = ftell(sf);
	fseek(sf, 0, SEEK_SET);
	if (slen <= 0 || slen > 65536) {
		fclose(sf);
		secure_zero(cred_key, sizeof(cred_key));
		return WAFFLE_FP_ERR_FORMAT;
	}
	uint8_t *sbuf = (uint8_t *)malloc((size_t)slen);
	if (!sbuf) { fclose(sf); secure_zero(cred_key, sizeof(cred_key)); return WAFFLE_FP_ERR_IO; }
	size_t sread = fread(sbuf, 1, (size_t)slen, sf);
	fclose(sf);
	waffle_sinf_info_t sinf;
	rc = (sread == (size_t)slen) ? waffle_fairplay_parse_sinf(sbuf, sread, &sinf) : WAFFLE_FP_ERR_IO;
	free(sbuf);
	if (rc != WAFFLE_FP_OK) { secure_zero(cred_key, sizeof(cred_key)); return rc; }

	FILE *mf = fopen(macho_path, "r+b");
	if (!mf) { secure_zero(cred_key, sizeof(cred_key)); return WAFFLE_FP_ERR_IO; }
	fseek(mf, 0, SEEK_END);
	long mlen = ftell(mf);
	fseek(mf, 0, SEEK_SET);
	if (mlen < 32) { fclose(mf); secure_zero(cred_key, sizeof(cred_key)); return WAFFLE_FP_ERR_FORMAT; }
	uint8_t *mbuf = (uint8_t *)malloc((size_t)mlen);
	if (!mbuf) { fclose(mf); secure_zero(cred_key, sizeof(cred_key)); return WAFFLE_FP_ERR_IO; }
	size_t mread = fread(mbuf, 1, (size_t)mlen, mf);
	if (mread != (size_t)mlen) {
		free(mbuf); fclose(mf); secure_zero(cred_key, sizeof(cred_key)); return WAFFLE_FP_ERR_IO;
	}

	uint32_t pages = 0;
	rc = waffle_fairplay_decrypt_macho_buf(mbuf, (size_t)mlen, cred_key, &sinf, &pages);
	secure_zero(cred_key, sizeof(cred_key));
	if (rc == WAFFLE_FP_OK && pages > 0u) {
		fseek(mf, 0, SEEK_SET);
		if (fwrite(mbuf, 1, (size_t)mlen, mf) != (size_t)mlen) {
			rc = WAFFLE_FP_ERR_IO;
		}
		fflush(mf);
	}
	free(mbuf);
	fclose(mf);
	if (out_pages_decrypted) *out_pages_decrypted = pages;
	return rc;
}

int waffle_fairplay_decrypt_bundle(const char *bundle_path, const char *cred_path)
{
	if (!bundle_path || !cred_path) return WAFFLE_FP_ERR_ARG;
	/* Derive <AppName> from <path>/<AppName>.app */
	const char *base = strrchr(bundle_path, '/');
	base = base ? base + 1 : bundle_path;
	size_t blen = strlen(base);
	if (blen > 4 && strcmp(base + blen - 4, ".app") == 0) {
		blen -= 4;
	}
	if (blen == 0 || blen > 128) return WAFFLE_FP_ERR_ARG;

	char app_name[132];
	memcpy(app_name, base, blen);
	app_name[blen] = '\0';

	char macho_path[512], sinf_path[512];
	int n1 = snprintf(macho_path, sizeof(macho_path), "%s/%s", bundle_path, app_name);
	int n2 = snprintf(sinf_path, sizeof(sinf_path), "%s/SC_Info/%s.sinf", bundle_path, app_name);
	if (n1 <= 0 || (size_t)n1 >= sizeof(macho_path) || n2 <= 0 || (size_t)n2 >= sizeof(sinf_path)) {
		return WAFFLE_FP_ERR_ARG;
	}
	return waffle_fairplay_decrypt_macho_file(macho_path, cred_path, sinf_path, NULL);
}
