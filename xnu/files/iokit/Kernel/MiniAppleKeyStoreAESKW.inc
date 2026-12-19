/*
 * MiniAppleKeyStoreAESKW.inc:
 * Pure-integer FIPS 197 AES-128, RFC 3394 AES-128 Key Wrap, device KEK derivation,
 * and HKw2 / legacy HKwr blob wrap/unwrap for MiniAppleKeyStore (Layer 4).
 *
 * Self-contained C/C++ compatible: zero float/double, zero strstr/memchr/strrchr.
 */

#ifndef MINI_APPLE_KEY_STORE_AESKW_INC
#define MINI_APPLE_KEY_STORE_AESKW_INC

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define AKS_HKW_MAX_KEY_LEN     64u
#define AKS_HKW2_HDR_LEN        8u
#define AKS_HKW2_VERSION        2u
#define AKS_HKW2_FLAG_PADDED    0x01u
#define AKS_HKW2_MAX_BLOB_LEN   (AKS_HKW2_HDR_LEN + AKS_HKW_MAX_KEY_LEN + 8u)

static const uint8_t kAKSWrapMarkLegacy[4] = { 'H', 'K', 'w', 'r' };
static const uint8_t kAKSWrapMarkV2[4]     = { 'H', 'K', 'w', '2' };

/* FIPS 197 AES S-box */
static const uint8_t kAKSAesSbox[256] = {
	0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
	0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
	0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
	0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
	0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
	0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
	0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
	0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
	0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
	0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
	0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
	0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
	0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
	0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
	0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
	0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16
};

/* FIPS 197 AES Inverse S-box */
static const uint8_t kAKSAesInvSbox[256] = {
	0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb,
	0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb,
	0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
	0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25,
	0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92,
	0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
	0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06,
	0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b,
	0x3a, 0x91, 0x11, 0x41, 0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
	0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e,
	0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b,
	0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
	0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f,
	0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef,
	0xa0, 0xe0, 0x3b, 0x4d, 0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
	0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d
};

static inline uint8_t
aks_gf_xtime(uint8_t x)
{
	return (uint8_t)((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0x00u));
}

static inline uint8_t
aks_gf_mul(uint8_t a, uint8_t b)
{
	uint8_t p = 0;

	for (unsigned i = 0; i < 8; i++) {
		if (b & 1u) {
			p ^= a;
		}
		a = aks_gf_xtime(a);
		b >>= 1;
	}
	return p;
}

static void
aks_aes128_expand_key(const uint8_t key[16], uint8_t rk[176])
{
	static const uint8_t rcon[10] = {
		0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36
	};
	memcpy(rk, key, 16);
	for (unsigned i = 4; i < 44; i++) {
		uint8_t t[4];
		memcpy(t, rk + (i - 1) * 4, 4);
		if ((i & 3u) == 0u) {
			uint8_t tmp = t[0];
			t[0] = (uint8_t)(kAKSAesSbox[t[1]] ^ rcon[(i / 4u) - 1u]);
			t[1] = kAKSAesSbox[t[2]];
			t[2] = kAKSAesSbox[t[3]];
			t[3] = kAKSAesSbox[tmp];
		}
		for (unsigned j = 0; j < 4; j++) {
			rk[i * 4 + j] = (uint8_t)(rk[(i - 4) * 4 + j] ^ t[j]);
		}
	}
}

static void
aks_aes128_add_round_key(uint8_t s[16], const uint8_t rk[16])
{
	for (unsigned i = 0; i < 16; i++) {
		s[i] ^= rk[i];
	}
}

static void
aks_aes128_encrypt_block(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16])
{
	uint8_t s[16];
	memcpy(s, in, 16);
	aks_aes128_add_round_key(s, rk);

	for (unsigned r = 1; r <= 10; r++) {
		uint8_t t[16];

		/* SubBytes + ShiftRows */
		t[0]  = kAKSAesSbox[s[0]];
		t[1]  = kAKSAesSbox[s[5]];
		t[2]  = kAKSAesSbox[s[10]];
		t[3]  = kAKSAesSbox[s[15]];
		t[4]  = kAKSAesSbox[s[4]];
		t[5]  = kAKSAesSbox[s[9]];
		t[6]  = kAKSAesSbox[s[14]];
		t[7]  = kAKSAesSbox[s[3]];
		t[8]  = kAKSAesSbox[s[8]];
		t[9]  = kAKSAesSbox[s[13]];
		t[10] = kAKSAesSbox[s[2]];
		t[11] = kAKSAesSbox[s[7]];
		t[12] = kAKSAesSbox[s[12]];
		t[13] = kAKSAesSbox[s[1]];
		t[14] = kAKSAesSbox[s[6]];
		t[15] = kAKSAesSbox[s[11]];

		if (r < 10) {
			/* MixColumns */
			for (unsigned c = 0; c < 4; c++) {
				uint8_t a0 = t[c * 4 + 0];
				uint8_t a1 = t[c * 4 + 1];
				uint8_t a2 = t[c * 4 + 2];
				uint8_t a3 = t[c * 4 + 3];
				uint8_t x  = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
				s[c * 4 + 0] = (uint8_t)(a0 ^ x ^ aks_gf_xtime((uint8_t)(a0 ^ a1)));
				s[c * 4 + 1] = (uint8_t)(a1 ^ x ^ aks_gf_xtime((uint8_t)(a1 ^ a2)));
				s[c * 4 + 2] = (uint8_t)(a2 ^ x ^ aks_gf_xtime((uint8_t)(a2 ^ a3)));
				s[c * 4 + 3] = (uint8_t)(a3 ^ x ^ aks_gf_xtime((uint8_t)(a3 ^ a0)));
			}
		} else {
			memcpy(s, t, 16);
		}
		aks_aes128_add_round_key(s, rk + r * 16);
	}
	memcpy(out, s, 16);
}

static void
aks_aes128_decrypt_block(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16])
{
	uint8_t s[16];
	memcpy(s, in, 16);
	aks_aes128_add_round_key(s, rk + 10 * 16);

	for (unsigned r = 9; r <= 9; r--) {
		uint8_t t[16];

		/* InvShiftRows + InvSubBytes */
		t[0]  = kAKSAesInvSbox[s[0]];
		t[1]  = kAKSAesInvSbox[s[13]];
		t[2]  = kAKSAesInvSbox[s[10]];
		t[3]  = kAKSAesInvSbox[s[7]];
		t[4]  = kAKSAesInvSbox[s[4]];
		t[5]  = kAKSAesInvSbox[s[1]];
		t[6]  = kAKSAesInvSbox[s[14]];
		t[7]  = kAKSAesInvSbox[s[11]];
		t[8]  = kAKSAesInvSbox[s[8]];
		t[9]  = kAKSAesInvSbox[s[5]];
		t[10] = kAKSAesInvSbox[s[2]];
		t[11] = kAKSAesInvSbox[s[15]];
		t[12] = kAKSAesInvSbox[s[12]];
		t[13] = kAKSAesInvSbox[s[9]];
		t[14] = kAKSAesInvSbox[s[6]];
		t[15] = kAKSAesInvSbox[s[3]];

		aks_aes128_add_round_key(t, rk + r * 16);

		if (r > 0) {
			/* InvMixColumns */
			for (unsigned c = 0; c < 4; c++) {
				uint8_t a0 = t[c * 4 + 0];
				uint8_t a1 = t[c * 4 + 1];
				uint8_t a2 = t[c * 4 + 2];
				uint8_t a3 = t[c * 4 + 3];
				s[c * 4 + 0] = (uint8_t)(aks_gf_mul(a0, 0x0e) ^ aks_gf_mul(a1, 0x0b) ^
				    aks_gf_mul(a2, 0x0d) ^ aks_gf_mul(a3, 0x09));
				s[c * 4 + 1] = (uint8_t)(aks_gf_mul(a0, 0x09) ^ aks_gf_mul(a1, 0x0e) ^
				    aks_gf_mul(a2, 0x0b) ^ aks_gf_mul(a3, 0x0d));
				s[c * 4 + 2] = (uint8_t)(aks_gf_mul(a0, 0x0d) ^ aks_gf_mul(a1, 0x09) ^
				    aks_gf_mul(a2, 0x0e) ^ aks_gf_mul(a3, 0x0b));
				s[c * 4 + 3] = (uint8_t)(aks_gf_mul(a0, 0x0b) ^ aks_gf_mul(a1, 0x0d) ^
				    aks_gf_mul(a2, 0x09) ^ aks_gf_mul(a3, 0x0e));
			}
		} else {
			memcpy(s, t, 16);
		}
	}
	memcpy(out, s, 16);
}

/*
 * RFC 3394 AES-128 Key Wrap (Section 2.2.1).
 * Input:  plaintext of n * 8 bytes (n >= 2, in_len <= AKS_HKW_MAX_KEY_LEN).
 * Output: ciphertext of (n + 1) * 8 bytes.
 * Returns 0 on success, -1 on invalid arguments.
 */
static int
aks_aes128_kw_wrap(const uint8_t kek[16], const uint8_t * in, size_t in_len,
    uint8_t * out, size_t * out_len)
{
	uint8_t rk[176];
	uint8_t A[8];
	uint8_t R[AKS_HKW_MAX_KEY_LEN];
	uint8_t B[16];
	size_t n;

	if (kek == NULL || in == NULL || out == NULL || out_len == NULL) {
		return -1;
	}
	if (in_len < 16 || in_len > AKS_HKW_MAX_KEY_LEN || (in_len & 7u) != 0u) {
		return -1;
	}

	n = in_len / 8u;
	aks_aes128_expand_key(kek, rk);
	memset(A, 0xA6, 8);
	memcpy(R, in, in_len);

	for (size_t j = 0; j < 6; j++) {
		for (size_t i = 1; i <= n; i++) {
			uint64_t t = (uint64_t)(n * j + i);
			uint8_t block[16];

			memcpy(block, A, 8);
			memcpy(block + 8, R + (i - 1) * 8, 8);
			aks_aes128_encrypt_block(rk, block, B);

			memcpy(A, B, 8);
			for (unsigned k = 0; k < 8; k++) {
				A[7 - k] ^= (uint8_t)((t >> (k * 8)) & 0xffu);
			}
			memcpy(R + (i - 1) * 8, B + 8, 8);
		}
	}

	memcpy(out, A, 8);
	memcpy(out + 8, R, in_len);
	*out_len = in_len + 8u;

	memset(rk, 0, sizeof(rk));
	memset(R, 0, sizeof(R));
	memset(B, 0, sizeof(B));
	return 0;
}

/*
 * RFC 3394 AES-128 Key Unwrap (Section 2.2.2).
 * Input:  ciphertext of (n + 1) * 8 bytes (n >= 2).
 * Output: plaintext of n * 8 bytes.
 * Returns 0 on success, -1 on invalid arguments or ICV mismatch (output zeroed).
 */
static int
aks_aes128_kw_unwrap(const uint8_t kek[16], const uint8_t * in, size_t in_len,
    uint8_t * out, size_t * out_len)
{
	uint8_t rk[176];
	uint8_t A[8];
	uint8_t R[AKS_HKW_MAX_KEY_LEN];
	uint8_t B[16];
	uint8_t icv_diff = 0;
	size_t n;

	if (kek == NULL || in == NULL || out == NULL || out_len == NULL) {
		return -1;
	}
	if (in_len < 24 || in_len > AKS_HKW_MAX_KEY_LEN + 8u || (in_len & 7u) != 0u) {
		return -1;
	}

	n = (in_len / 8u) - 1u;
	aks_aes128_expand_key(kek, rk);
	memcpy(A, in, 8);
	memcpy(R, in + 8, n * 8u);

	for (size_t j = 6; j > 0; j--) {
		for (size_t i = n; i >= 1; i--) {
			uint64_t t = (uint64_t)(n * (j - 1) + i);
			uint8_t block[16];

			memcpy(block, A, 8);
			for (unsigned k = 0; k < 8; k++) {
				block[7 - k] ^= (uint8_t)((t >> (k * 8)) & 0xffu);
			}
			memcpy(block + 8, R + (i - 1) * 8, 8);
			aks_aes128_decrypt_block(rk, block, B);

			memcpy(A, B, 8);
			memcpy(R + (i - 1) * 8, B + 8, 8);
		}
	}

	for (unsigned k = 0; k < 8; k++) {
		icv_diff |= (uint8_t)(A[k] ^ 0xA6u);
	}

	memset(rk, 0, sizeof(rk));
	memset(B, 0, sizeof(B));

	if (icv_diff != 0) {
		memset(R, 0, sizeof(R));
		memset(out, 0, n * 8u);
		*out_len = 0;
		return -1;
	}

	memcpy(out, R, n * 8u);
	*out_len = n * 8u;
	memset(R, 0, sizeof(R));
	return 0;
}

/*
 * Deterministic 128-bit KEK derivation from a device-unique seed using AES-128 CBC-MAC
 * with a fixed domain-separation key, followed by a length-domain finalization block.
 */
static void
aks_derive_kek(const uint8_t * seed, size_t seed_len, uint8_t out_kek[16])
{
	static const uint8_t kDomainKey[16] = {
		'W', 'a', 'f', 'f', 'l', 'e', 'A', 'K',
		'S', '-', 'K', 'E', 'K', '-', 'v', '2'
	};
	uint8_t rk[176];
	uint8_t state[16];
	size_t off = 0;

	aks_aes128_expand_key(kDomainKey, rk);
	memset(state, 0, sizeof(state));

	while (off < seed_len) {
		size_t chunk = seed_len - off;
		if (chunk > 16) {
			chunk = 16;
		}
		for (size_t i = 0; i < chunk; i++) {
			state[i] ^= seed[off + i];
		}
		aks_aes128_encrypt_block(rk, state, state);
		off += chunk;
	}

	/* Finalize with seed_len and domain tag so empty/short seeds are well-mixed. */
	state[0]  ^= 0x48; /* 'H' */
	state[1]  ^= 0x4B; /* 'K' */
	state[2]  ^= 0x77; /* 'w' */
	state[3]  ^= 0x32; /* '2' */
	state[4]  ^= (uint8_t)(seed_len & 0xffu);
	state[5]  ^= (uint8_t)((seed_len >> 8) & 0xffu);
	state[6]  ^= (uint8_t)((seed_len >> 16) & 0xffu);
	state[7]  ^= (uint8_t)((seed_len >> 24) & 0xffu);
	aks_aes128_encrypt_block(rk, state, out_kek);
	memset(rk, 0, sizeof(rk));
}

/*
 * Derive a header-bound 128-bit KEK from the device KEK and the 8-byte HKw2 header.
 * Any 1-bit flip in the header changes the derived KEK and causes RFC 3394 ICV failure.
 */
static void
aks_hkw2_derive_hdr_kek(const uint8_t device_kek[16], const uint8_t hdr[8], uint8_t out_kek[16])
{
	uint8_t rk[176];
	uint8_t block[16];

	aks_aes128_expand_key(device_kek, rk);
	memcpy(block, hdr, 8);
	block[8]  = 'A';
	block[9]  = 'K';
	block[10] = 'S';
	block[11] = 'K';
	block[12] = 'W';
	block[13] = 'H';
	block[14] = 'D';
	block[15] = 'R';
	aks_aes128_encrypt_block(rk, block, out_kek);
	memset(rk, 0, sizeof(rk));
}

/*
 * Wrap a plaintext key (1..64 bytes) into an HKw2 blob:
 *   [0..3]  'H','K','w','2'
 *   [4]     key_class
 *   [5]     flags (bit 0: zero-padded to 8-byte multiple >= 16)
 *   [6]     orig_len (1..64)
 *   [7]     version (2)
 *   [8..]   RFC 3394 AES-128-KW ciphertext (padded_len + 8 bytes)
 */
static int
aks_hkw2_wrap(const uint8_t device_kek[16], uint8_t key_class,
    const uint8_t * plain, size_t plain_len, uint8_t * out, size_t * out_len)
{
	uint8_t hdr[AKS_HKW2_HDR_LEN];
	uint8_t padded[AKS_HKW_MAX_KEY_LEN];
	uint8_t hdr_kek[16];
	size_t padded_len;
	size_t kw_len = 0;
	uint8_t flags = 0;
	int rc;

	if (device_kek == NULL || plain == NULL || out == NULL || out_len == NULL) {
		return -1;
	}
	if (plain_len == 0 || plain_len > AKS_HKW_MAX_KEY_LEN) {
		return -1;
	}

	padded_len = (plain_len + 7u) & ~7u;
	if (padded_len < 16u) {
		padded_len = 16u;
	}
	if (padded_len != plain_len) {
		flags |= AKS_HKW2_FLAG_PADDED;
	}

	memset(padded, 0, padded_len);
	memcpy(padded, plain, plain_len);

	memcpy(hdr, kAKSWrapMarkV2, 4);
	hdr[4] = key_class;
	hdr[5] = flags;
	hdr[6] = (uint8_t)plain_len;
	hdr[7] = AKS_HKW2_VERSION;

	aks_hkw2_derive_hdr_kek(device_kek, hdr, hdr_kek);
	memcpy(out, hdr, AKS_HKW2_HDR_LEN);
	rc = aks_aes128_kw_wrap(hdr_kek, padded, padded_len, out + AKS_HKW2_HDR_LEN, &kw_len);

	memset(padded, 0, sizeof(padded));
	memset(hdr_kek, 0, sizeof(hdr_kek));
	if (rc != 0) {
		return -1;
	}
	*out_len = AKS_HKW2_HDR_LEN + kw_len;
	return 0;
}

/*
 * Unwrap an HKw2 blob and verify RFC 3394 ICV and padding integrity.
 * Returns 0 on success, -1 on tamper / format error.
 */
static int
aks_hkw2_unwrap(const uint8_t device_kek[16], const uint8_t * blob, size_t blob_len,
    uint8_t * out_class, uint8_t * plain, size_t * plain_len)
{
	uint8_t hdr_kek[16];
	uint8_t padded[AKS_HKW_MAX_KEY_LEN];
	size_t padded_len = 0;
	uint8_t flags;
	uint8_t orig_len;
	uint8_t pad_diff = 0;
	int rc;

	if (device_kek == NULL || blob == NULL || plain == NULL || plain_len == NULL) {
		return -1;
	}
	if (blob_len < AKS_HKW2_HDR_LEN + 24u || blob_len > AKS_HKW2_MAX_BLOB_LEN) {
		return -1;
	}
	if (memcmp(blob, kAKSWrapMarkV2, 4) != 0 || blob[7] != AKS_HKW2_VERSION) {
		return -1;
	}

	flags = blob[5];
	orig_len = blob[6];
	if ((flags & ~AKS_HKW2_FLAG_PADDED) != 0 || orig_len == 0 || orig_len > AKS_HKW_MAX_KEY_LEN) {
		return -1;
	}

	aks_hkw2_derive_hdr_kek(device_kek, blob, hdr_kek);
	rc = aks_aes128_kw_unwrap(hdr_kek, blob + AKS_HKW2_HDR_LEN,
	    blob_len - AKS_HKW2_HDR_LEN, padded, &padded_len);
	memset(hdr_kek, 0, sizeof(hdr_kek));
	if (rc != 0) {
		memset(padded, 0, sizeof(padded));
		return -1;
	}

	if (orig_len > padded_len) {
		memset(padded, 0, sizeof(padded));
		return -1;
	}
	if ((flags & AKS_HKW2_FLAG_PADDED) == 0 && orig_len != padded_len) {
		memset(padded, 0, sizeof(padded));
		return -1;
	}
	for (size_t i = orig_len; i < padded_len; i++) {
		pad_diff |= padded[i];
	}
	if (pad_diff != 0) {
		memset(padded, 0, sizeof(padded));
		return -1;
	}

	if (out_class != NULL) {
		*out_class = blob[4];
	}
	memcpy(plain, padded, orig_len);
	*plain_len = orig_len;
	memset(padded, 0, sizeof(padded));
	return 0;
}

/* Legacy HKwr XOR mix (backward compatibility for unwrapping pre-L4 blobs). */
static void
aks_legacy_wrap_mix(uint8_t * bytes, size_t length)
{
	for (size_t i = 0; i < length; i++) {
		bytes[i] ^= (uint8_t)(0x5a + 37 * i);
	}
}

static int
aks_legacy_hkwr_unwrap(const uint8_t * blob, size_t blob_len,
    uint8_t * plain, size_t * plain_len)
{
	if (blob == NULL || plain == NULL || plain_len == NULL) {
		return -1;
	}
	if (blob_len <= 8u || blob_len > 8u + AKS_HKW_MAX_KEY_LEN ||
	    memcmp(blob, kAKSWrapMarkLegacy, 4) != 0) {
		return -1;
	}
	memcpy(plain, blob + 8, blob_len - 8u);
	aks_legacy_wrap_mix(plain, blob_len - 8u);
	*plain_len = blob_len - 8u;
	return 0;
}

#endif /* MINI_APPLE_KEY_STORE_AESKW_INC */
