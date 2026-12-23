/*
 * The arithmetic of WPA2 with a passphrase (lx_wpa.h): SHA-1 and HMAC over it (FIPS 180, RFC
 * 2104), the key of a name and a passphrase (PBKDF2, RFC 8018), the function that makes the
 * handshake's keys out of that key, two addresses and two nonces (IEEE 802.11-2020, 12.7.1.2),
 * AES decryption and the unwrapping of a key with it (FIPS 197, RFC 3394), and the messages of
 * the four-way and the group-key handshake (12.7.6, 12.7.7; figure 12-35 is the layout).
 *
 * Nothing here is taken from another implementation; the tests in tools/wpa-test check it
 * against the standards' own examples and against Python's hashlib and "cryptography".
 * Nothing here is written for speed, and nothing here says a key in a message.
 */
#ifdef _KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#else
#include <stdint.h>
#include <string.h>
#endif

#include "lx_wpa.h"

/* ---- SHA-1 ------------------------------------------------------------------------------------ */

struct sha1 {
	uint32_t h[5];
	uint64_t length;			/* bytes so far */
	uint8_t block[64];
};

static uint32_t
rol(uint32_t x, unsigned n)
{
	return (x << n | x >> (32 - n));
}

static void
sha1_block(uint32_t h[5], const uint8_t *p)
{
	uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];

	for (unsigned t = 0; t < 16; t++) {
		w[t] = (uint32_t)p[4 * t] << 24 | (uint32_t)p[4 * t + 1] << 16 | (uint32_t)p[4 * t + 2] << 8 | p[4 * t + 3];
	}
	for (unsigned t = 16; t < 80; t++) {
		w[t] = rol(w[t - 3] ^ w[t - 8] ^ w[t - 14] ^ w[t - 16], 1);
	}
	for (unsigned t = 0; t < 80; t++) {
		uint32_t f = t < 20 ? ((b & c) | (~b & d)) + 0x5a827999 : t < 40 ? (b ^ c ^ d) + 0x6ed9eba1 : t < 60 ?
		    ((b & c) | (b & d) | (c & d)) + 0x8f1bbcdc : (b ^ c ^ d) + 0xca62c1d6;
		uint32_t next = rol(a, 5) + f + e + w[t];

		e = d;
		d = c;
		c = rol(b, 30);
		b = a;
		a = next;
	}
	h[0] += a;
	h[1] += b;
	h[2] += c;
	h[3] += d;
	h[4] += e;
}

static void
sha1_begin(struct sha1 *s)
{
	s->h[0] = 0x67452301;
	s->h[1] = 0xefcdab89;
	s->h[2] = 0x98badcfe;
	s->h[3] = 0x10325476;
	s->h[4] = 0xc3d2e1f0;
	s->length = 0;
}

static void
sha1_more(struct sha1 *s, const uint8_t *data, unsigned length)
{
	for (unsigned i = 0; i < length; i++) {
		s->block[s->length++ % 64] = data[i];
		if (s->length % 64 == 0) {
			sha1_block(s->h, s->block);
		}
	}
}

static void
sha1_end(struct sha1 *s, uint8_t digest[20])
{
	uint64_t bits = s->length * 8;
	uint8_t tail[8];

	sha1_more(s, (const uint8_t *)"\x80", 1);
	while (s->length % 64 != 56) {
		sha1_more(s, (const uint8_t *)"", 1);
	}
	for (unsigned i = 0; i < 8; i++) {
		tail[i] = (uint8_t)(bits >> (56 - 8 * i));
	}
	sha1_more(s, tail, 8);
	for (unsigned i = 0; i < 20; i++) {
		digest[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i % 4)));
	}
}

/* HMAC-SHA1 of several pieces in a row. */
static void
hmac_sha1(const uint8_t *key, unsigned key_length, const uint8_t *const pieces[], const unsigned lengths[], unsigned count,
    uint8_t digest[20])
{
	uint8_t pad[64], hashed[20], inner[20];
	struct sha1 s;

	if (key_length > 64) {
		sha1_begin(&s);
		sha1_more(&s, key, key_length);
		sha1_end(&s, hashed);
		key = hashed;
		key_length = 20;
	}
	for (unsigned i = 0; i < 64; i++) {
		pad[i] = (i < key_length ? key[i] : 0) ^ 0x36;
	}
	sha1_begin(&s);
	sha1_more(&s, pad, 64);
	for (unsigned i = 0; i < count; i++) {
		sha1_more(&s, pieces[i], lengths[i]);
	}
	sha1_end(&s, inner);
	for (unsigned i = 0; i < 64; i++) {
		pad[i] ^= 0x36 ^ 0x5c;
	}
	sha1_begin(&s);
	sha1_more(&s, pad, 64);
	sha1_more(&s, inner, 20);
	sha1_end(&s, digest);
	memset(pad, 0, sizeof(pad));
	memset(inner, 0, sizeof(inner));
}

/* ---- the key of a name and a passphrase -------------------------------------------------------- */

/* PBKDF2 with HMAC-SHA1, 4096 rounds, 32 bytes: two blocks of 20, of the second the first 12. */
void
lx_wpa_pmk(const unsigned char *passphrase, unsigned passphrase_length, const unsigned char *name, unsigned name_length,
    unsigned char pmk[32])
{
	for (unsigned block = 1; block <= 2; block++) {
		const uint8_t number[4] = { 0, 0, 0, (uint8_t)block };
		const uint8_t *first[2] = { name, number };
		const unsigned first_lengths[2] = { name_length, 4 };
		uint8_t u[20], sum[20];

		hmac_sha1(passphrase, passphrase_length, first, first_lengths, 2, u);
		memcpy(sum, u, 20);
		for (unsigned round = 1; round < 4096; round++) {
			const uint8_t *again[1] = { u };
			const unsigned again_lengths[1] = { 20 };

			hmac_sha1(passphrase, passphrase_length, again, again_lengths, 1, u);
			for (unsigned i = 0; i < 20; i++) {
				sum[i] ^= u[i];
			}
		}
		memcpy(pmk + 20 * (block - 1), sum, block == 1 ? 20 : 12);
		memset(u, 0, sizeof(u));
		memset(sum, 0, sizeof(sum));
	}
}

/*
 * Two bytes of the key's SHA-1, for the log: two joins with the same fingerprint were given the same key. Sixteen
 * bits of a hash tell nothing usable about the key itself.
 */
unsigned
lx_wpa_fingerprint(const unsigned char pmk[32])
{
	struct sha1 s;
	uint8_t digest[20];

	sha1_begin(&s);
	sha1_more(&s, pmk, 32);
	sha1_end(&s, digest);
	return (unsigned)digest[0] << 8 | digest[1];
}

/* The standard's PRF: HMAC-SHA1 of (label, a zero byte, data, a counter byte), block after block. */
static void
prf(const uint8_t *key, unsigned key_length, const char *label, const uint8_t *data, unsigned data_length, uint8_t *out,
    unsigned out_length)
{
	uint8_t zero = 0, counter = 0, digest[20];
	const uint8_t *pieces[4] = { (const uint8_t *)label, &zero, data, &counter };
	const unsigned lengths[4] = { (unsigned)strlen(label), 1, data_length, 1 };

	for (unsigned done = 0; done < out_length; done += 20, counter++) {
		hmac_sha1(key, key_length, pieces, lengths, 4, digest);
		memcpy(out + done, digest, out_length - done < 20 ? out_length - done : 20);
	}
	memset(digest, 0, sizeof(digest));
}

/* ---- AES-128, decryption only, and the unwrapping of a key --------------------------------------- */

static uint8_t sbox[256], inverse_sbox[256];

static uint8_t
times(uint8_t a, uint8_t b)			/* in GF(2^8) modulo x^8 + x^4 + x^3 + x + 1 */
{
	uint8_t product = 0;

	for (; b != 0; b >>= 1) {
		if (b & 1) {
			product ^= a;
		}
		a = (uint8_t)(a << 1 ^ (a & 0x80 ? 0x1b : 0));
	}
	return (product);
}

/* FIPS 197, 5.1.1: a byte's inverse in the field, then the affine map. */
static void
aes_tables(void)
{
	if (sbox[0] != 0) {
		return;
	}
	for (unsigned x = 0; x < 256; x++) {
		uint8_t inverse = 0, s;

		for (unsigned y = 1; y < 256 && x != 0; y++) {
			if (times((uint8_t)x, (uint8_t)y) == 1) {
				inverse = (uint8_t)y;
				break;
			}
		}
		s = inverse;
		for (unsigned i = 1; i < 5; i++) {
			s ^= (uint8_t)(inverse << i | inverse >> (8 - i));
		}
		s ^= 0x63;
		sbox[x] = s;
		inverse_sbox[s] = (uint8_t)x;
	}
}

static void
aes_keys(const uint8_t key[16], uint8_t round_keys[176])
{
	uint8_t constant = 1;

	aes_tables();
	memcpy(round_keys, key, 16);
	for (unsigned i = 16; i < 176; i += 4) {
		uint8_t word[4];

		memcpy(word, round_keys + i - 4, 4);
		if (i % 16 == 0) {
			uint8_t first = word[0];

			word[0] = sbox[word[1]] ^ constant;
			word[1] = sbox[word[2]];
			word[2] = sbox[word[3]];
			word[3] = sbox[first];
			constant = times(constant, 2);
		}
		for (unsigned j = 0; j < 4; j++) {
			round_keys[i + j] = round_keys[i - 16 + j] ^ word[j];
		}
	}
}

/* FIPS 197, 5.3: the inverse cipher on one block (bytes in column order: byte r of column c is s[4c + r]). */
static void
aes_decrypt(const uint8_t round_keys[176], uint8_t s[16])
{
	for (unsigned i = 0; i < 16; i++) {
		s[i] ^= round_keys[160 + i];
	}
	for (int round = 9; round >= 0; round--) {
		uint8_t t[16];

		for (unsigned c = 0; c < 4; c++) {		/* the rows shifted back, and the bytes substituted back */
			for (unsigned r = 0; r < 4; r++) {
				t[4 * ((c + r) % 4) + r] = inverse_sbox[s[4 * c + r]];
			}
		}
		for (unsigned i = 0; i < 16; i++) {
			t[i] ^= round_keys[16 * round + i];
		}
		if (round == 0) {
			memcpy(s, t, 16);
			break;
		}
		for (unsigned c = 0; c < 4; c++) {		/* the columns mixed back */
			const uint8_t *a = t + 4 * c;

			s[4 * c + 0] = times(a[0], 14) ^ times(a[1], 11) ^ times(a[2], 13) ^ times(a[3], 9);
			s[4 * c + 1] = times(a[0], 9) ^ times(a[1], 14) ^ times(a[2], 11) ^ times(a[3], 13);
			s[4 * c + 2] = times(a[0], 13) ^ times(a[1], 9) ^ times(a[2], 14) ^ times(a[3], 11);
			s[4 * c + 3] = times(a[0], 11) ^ times(a[1], 13) ^ times(a[2], 9) ^ times(a[3], 14);
		}
	}
}

/*
 * RFC 3394, 2.2.2: `wrapped` is 8 bytes longer than what comes out, which goes to `plain`. 0, or -1
 * if the length is not one a wrapped key has or the check value does not come out.
 */
static int
aes_unwrap(const uint8_t kek[16], const uint8_t *wrapped, unsigned length, uint8_t *plain)
{
	unsigned n = length / 8 - 1;
	uint8_t round_keys[176], a[8], block[16];
	int good = 0;

	if (length % 8 != 0 || length < 24) {
		return (-1);
	}
	aes_keys(kek, round_keys);
	memcpy(a, wrapped, 8);
	memcpy(plain, wrapped + 8, 8 * n);
	for (int j = 5; j >= 0; j--) {
		for (unsigned i = n; i >= 1; i--) {
			uint64_t t = (uint64_t)n * (unsigned)j + i;

			memcpy(block, a, 8);
			for (unsigned k = 0; k < 8; k++) {
				block[7 - k] ^= (uint8_t)(t >> (8 * k));
			}
			memcpy(block + 8, plain + 8 * (i - 1), 8);
			aes_decrypt(round_keys, block);
			memcpy(a, block, 8);
			memcpy(plain + 8 * (i - 1), block + 8, 8);
		}
	}
	for (unsigned i = 0; i < 8; i++) {
		good |= a[i] ^ 0xa6;
	}
	memset(round_keys, 0, sizeof(round_keys));
	memset(block, 0, sizeof(block));
	return (good == 0 ? 0 : -1);
}

/* ---- SHA-256, HMAC-SHA256 & KDF-SHA256-384 (IEEE 802.11-2020 12.7.1.7.2, AKM 6) ------------------- */

struct sha256 {
	uint32_t h[8];
	uint64_t length;
	uint8_t block[64];
};

static uint32_t
ror(uint32_t x, unsigned n)
{
	return (x >> n | x << (32 - n));
}

static void
sha256_block(uint32_t h[8], const uint8_t *p)
{
	static const uint32_t k[64] = {
		0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
		0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
		0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
		0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
		0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
		0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
		0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
		0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
	};
	uint32_t w[64], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];

	for (unsigned t = 0; t < 16; t++) {
		w[t] = (uint32_t)p[4 * t] << 24 | (uint32_t)p[4 * t + 1] << 16 | (uint32_t)p[4 * t + 2] << 8 | p[4 * t + 3];
	}
	for (unsigned t = 16; t < 64; t++) {
		uint32_t s0 = ror(w[t - 15], 7) ^ ror(w[t - 15], 18) ^ (w[t - 15] >> 3);
		uint32_t s1 = ror(w[t - 2], 17) ^ ror(w[t - 2], 19) ^ (w[t - 2] >> 10);
		w[t] = w[t - 16] + s0 + w[t - 7] + s1;
	}
	for (unsigned t = 0; t < 64; t++) {
		uint32_t S1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25);
		uint32_t ch = (e & f) ^ (~e & g);
		uint32_t t1 = hh + S1 + ch + k[t] + w[t];
		uint32_t S0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22);
		uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint32_t t2 = S0 + maj;

		hh = g; g = f; f = e; e = d + t1;
		d = c; c = b; b = a; a = t1 + t2;
	}
	h[0] += a; h[1] += b; h[2] += c; h[3] += d;
	h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

static void
sha256_begin(struct sha256 *s)
{
	s->h[0] = 0x6a09e667u; s->h[1] = 0xbb67ae85u; s->h[2] = 0x3c6ef372u; s->h[3] = 0xa54ff53au;
	s->h[4] = 0x510e527fu; s->h[5] = 0x9b05688cu; s->h[6] = 0x1f83d9abu; s->h[7] = 0x5be0cd19u;
	s->length = 0;
}

static void
sha256_more(struct sha256 *s, const uint8_t *data, unsigned length)
{
	for (unsigned i = 0; i < length; i++) {
		s->block[s->length++ % 64] = data[i];
		if (s->length % 64 == 0) {
			sha256_block(s->h, s->block);
		}
	}
}

static void
sha256_end(struct sha256 *s, uint8_t digest[32])
{
	uint64_t bits = s->length * 8;
	uint8_t tail[8];

	sha256_more(s, (const uint8_t *)"\x80", 1);
	while (s->length % 64 != 56) {
		sha256_more(s, (const uint8_t *)"", 1);
	}
	for (unsigned i = 0; i < 8; i++) {
		tail[i] = (uint8_t)(bits >> (56 - 8 * i));
	}
	sha256_more(s, tail, 8);
	for (unsigned i = 0; i < 32; i++) {
		digest[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i % 4)));
	}
}

static void
hmac_sha256(const uint8_t *key, unsigned key_length, const uint8_t *const pieces[], const unsigned lengths[], unsigned count,
    uint8_t digest[32])
{
	uint8_t pad[64], hashed[32], inner[32];
	struct sha256 s;

	if (key_length > 64) {
		sha256_begin(&s);
		sha256_more(&s, key, key_length);
		sha256_end(&s, hashed);
		key = hashed;
		key_length = 32;
	}
	memset(pad, 0x36, 64);
	for (unsigned i = 0; i < key_length; i++) pad[i] ^= key[i];
	sha256_begin(&s);
	sha256_more(&s, pad, 64);
	for (unsigned i = 0; i < count; i++) sha256_more(&s, pieces[i], lengths[i]);
	sha256_end(&s, inner);
	memset(pad, 0x5c, 64);
	for (unsigned i = 0; i < key_length; i++) pad[i] ^= key[i];
	sha256_begin(&s);
	sha256_more(&s, pad, 64);
	sha256_more(&s, inner, 32);
	sha256_end(&s, digest);
	memset(pad, 0, sizeof(pad));
	memset(hashed, 0, sizeof(hashed));
	memset(inner, 0, sizeof(inner));
}

/* IEEE 802.11-2020 KDF-SHA256-384 (little-endian 16-bit counter & bit-length). */
static void
kdf_sha256(const uint8_t *key, unsigned key_length, const char *label, const uint8_t *context, unsigned context_length,
    uint8_t *out, unsigned out_length)
{
	uint8_t bits_le[2] = { (uint8_t)((out_length * 8u) & 0xffu), (uint8_t)((out_length * 8u) >> 8) };
	unsigned label_length = 0;

	while (label[label_length] != '\0') label_length++;
	for (unsigned at = 0, iter = 1; at < out_length; iter++) {
		uint8_t iter_le[2] = { (uint8_t)(iter & 0xffu), (uint8_t)(iter >> 8) };
		const uint8_t *pieces[4] = { iter_le, (const uint8_t *)label, context, bits_le };
		const unsigned lengths[4] = { 2, label_length, context_length, 2 };
		uint8_t digest[32];
		unsigned take = out_length - at < 32 ? out_length - at : 32;

		hmac_sha256(key, key_length, pieces, lengths, 4, digest);
		memcpy(out + at, digest, take);
		at += take;
		memset(digest, 0, sizeof(digest));
	}
}

void
lx_wpa_sha256_multi(const unsigned char *const pieces[], const unsigned lengths[], unsigned count, unsigned char digest[32])
{
	struct sha256 s;

	sha256_begin(&s);
	for (unsigned i = 0; i < count; i++) {
		if (lengths[i] != 0) {
			sha256_more(&s, pieces[i], lengths[i]);
		}
	}
	sha256_end(&s, digest);
	memset(&s, 0, sizeof(s));
}

void
lx_wpa_hmac_sha256(const unsigned char *key, unsigned key_length, const unsigned char *const pieces[],
    const unsigned lengths[], unsigned count, unsigned char digest[32])
{
	hmac_sha256(key, key_length, pieces, lengths, count, digest);
}

void
lx_wpa_kdf_sha256(const unsigned char *key, unsigned key_length, const char *label, const unsigned char *context,
    unsigned context_length, unsigned char *out, unsigned out_length)
{
	kdf_sha256(key, key_length, label, context, context_length, out, out_length);
}

/* ---- AES-128-CMAC (RFC 4493) for EAPOL-Key desc v3 MIC & 802.11w BIP-CMAC-128 scaffold ------------ */

static void
aes128_encrypt_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
	static const uint8_t sbox[256] = {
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
		0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
	};
	uint8_t rk[176], s[16];

	aes_keys(key, rk);
	memcpy(s, in, 16);
	for (unsigned i = 0; i < 16; i++) s[i] ^= rk[i];
	for (unsigned r = 1; r <= 10; r++) {
		uint8_t t[16];
		for (unsigned i = 0; i < 16; i++) s[i] = sbox[s[i]];
		t[0]=s[0]; t[1]=s[5]; t[2]=s[10]; t[3]=s[15];
		t[4]=s[4]; t[5]=s[9]; t[6]=s[14]; t[7]=s[3];
		t[8]=s[8]; t[9]=s[13]; t[10]=s[2]; t[11]=s[7];
		t[12]=s[12]; t[13]=s[1]; t[14]=s[6]; t[15]=s[11];
		if (r < 10) {
			for (unsigned c = 0; c < 16; c += 4) {
				uint8_t a0=t[c], a1=t[c+1], a2=t[c+2], a3=t[c+3];
				uint8_t x0=(uint8_t)((a0<<1)^(a0&0x80?0x1b:0)), x1=(uint8_t)((a1<<1)^(a1&0x80?0x1b:0));
				uint8_t x2=(uint8_t)((a2<<1)^(a2&0x80?0x1b:0)), x3=(uint8_t)((a3<<1)^(a3&0x80?0x1b:0));
				s[c]   = x0 ^ x1 ^ a1 ^ a2 ^ a3;
				s[c+1] = a0 ^ x1 ^ x2 ^ a2 ^ a3;
				s[c+2] = a0 ^ a1 ^ x2 ^ x3 ^ a3;
				s[c+3] = x0 ^ a0 ^ a1 ^ a2 ^ x3;
			}
		} else {
			memcpy(s, t, 16);
		}
		for (unsigned i = 0; i < 16; i++) s[i] ^= rk[r * 16 + i];
	}
	memcpy(out, s, 16);
	memset(rk, 0, sizeof(rk));
}

static void
cmac_subkey(const uint8_t in[16], uint8_t out[16])
{
	uint8_t carry = 0;
	for (int i = 15; i >= 0; i--) {
		out[i] = (uint8_t)((in[i] << 1) | carry);
		carry = (in[i] >> 7) & 1;
	}
	if (in[0] & 0x80) out[15] ^= 0x87;
}

static void
aes128_cmac(const uint8_t key[16], const uint8_t *const pieces[], const unsigned lengths[], unsigned count, uint8_t mac[16])
{
	uint8_t zero[16] = { 0 }, L[16], k1[16], k2[16], x[16] = { 0 }, blk[16];
	unsigned total = 0, pos = 0;

	aes128_encrypt_block(key, zero, L);
	cmac_subkey(L, k1);
	cmac_subkey(k1, k2);
	for (unsigned i = 0; i < count; i++) total += lengths[i];
	for (unsigned i = 0; i < count; i++) {
		for (unsigned j = 0; j < lengths[i]; j++) {
			blk[pos++] = pieces[i][j];
			if (pos == 16 && (i + 1 < count || j + 1 < lengths[i])) {
				for (unsigned k = 0; k < 16; k++) x[k] ^= blk[k];
				aes128_encrypt_block(key, x, x);
				pos = 0;
			}
		}
	}
	if (total > 0 && pos == 16) {
		for (unsigned k = 0; k < 16; k++) blk[k] ^= k1[k];
	} else {
		blk[pos] = 0x80;
		for (unsigned k = pos + 1; k < 16; k++) blk[k] = 0;
		for (unsigned k = 0; k < 16; k++) blk[k] ^= k2[k];
	}
	for (unsigned k = 0; k < 16; k++) x[k] ^= blk[k];
	aes128_encrypt_block(key, x, mac);
	memset(L, 0, sizeof(L)); memset(k1, 0, sizeof(k1)); memset(k2, 0, sizeof(k2));
}

/* ---- the handshake -------------------------------------------------------------------------------- */

/*
 * A key message, after the four bytes every EAPOL frame begins with (version, type 3, length):
 *   4 the kind of descriptor (2: RSN)     5 what the message is (bits below)     7 key length
 *   9 replay counter (8)     17 nonce (32)     49 IV (16)     65 RSC (8)     73 reserved (8)
 *   81 MIC (16)     97 length of the key data     99 key data
 */
#define AT_KIND		4
#define AT_INFO		5
#define AT_REPLAY	9
#define AT_NONCE	17
#define AT_RSC		65
#define AT_MIC		81
#define AT_DATA_LENGTH	97
#define AT_DATA		99
#define MESSAGE_MOST	640

#define INFO_VERSION	0x0007			/* 2: HMAC-SHA1 for the MIC, the AES key wrap for the key data */
#define INFO_PAIRWISE	0x0008
#define INFO_INSTALL	0x0040
#define INFO_ACK	0x0080
#define INFO_MIC	0x0100
#define INFO_SECURE	0x0200
#define INFO_ENCRYPTED	0x1000

static void
mic_of(const struct lx_wpa *wpa, unsigned desc_ver, const uint8_t *message, unsigned length, uint8_t mic[16])
{
	const uint8_t zeros[16] = { 0 };
	const uint8_t *pieces[3] = { message, zeros, message + AT_MIC + 16 };
	const unsigned lengths[3] = { AT_MIC, 16, length - AT_MIC - 16 };
	uint8_t digest[20];

	if (desc_ver == 3 || desc_ver == 0) {
		aes128_cmac(wpa->kck, pieces, lengths, 3, mic);
		return;
	}
	hmac_sha1(wpa->kck, 16, pieces, lengths, 3, digest);
	memcpy(mic, digest, 16);
}

/* The keys of the handshake and the pairwise key, from the PMK, both addresses and both nonces. */
static void
derive(struct lx_wpa *wpa, unsigned desc_ver)
{
	uint8_t data[76], keys[48];
	int own_first = memcmp(wpa->own, wpa->peer, 6) < 0, own_nonce_first = memcmp(wpa->own_nonce, wpa->peer_nonce, 32) < 0;

	memcpy(data, own_first ? wpa->own : wpa->peer, 6);
	memcpy(data + 6, own_first ? wpa->peer : wpa->own, 6);
	memcpy(data + 12, own_nonce_first ? wpa->own_nonce : wpa->peer_nonce, 32);
	memcpy(data + 44, own_nonce_first ? wpa->peer_nonce : wpa->own_nonce, 32);
	if (desc_ver == 3 || desc_ver == 0) {
		kdf_sha256(wpa->pmk, 32, "Pairwise key expansion", data, sizeof(data), keys, sizeof(keys));
	} else {
		prf(wpa->pmk, 32, "Pairwise key expansion", data, sizeof(data), keys, sizeof(keys));
	}
	memcpy(wpa->kck, keys, 16);
	memcpy(wpa->kek, keys + 16, 16);
	memcpy(wpa->pairwise, keys + 32, 16);
	memset(keys, 0, sizeof(keys));
	wpa->have_keys = 1;
}

/* Our message in answer to `message`: the same counter, our bits, our nonce and key data if any, signed. */
static void
answer(const struct lx_wpa *wpa, const uint8_t *message, unsigned info, const uint8_t *nonce, const uint8_t *data,
    unsigned data_length, uint8_t *reply, unsigned *reply_length)
{
	unsigned length = AT_DATA + data_length;

	memset(reply, 0, length);
	reply[0] = message[0];
	reply[1] = 3;
	reply[2] = (uint8_t)((length - 4) >> 8);
	reply[3] = (uint8_t)(length - 4);
	reply[AT_KIND] = 2;
	reply[AT_INFO] = (uint8_t)(info >> 8);
	reply[AT_INFO + 1] = (uint8_t)info;
	memcpy(reply + AT_REPLAY, message + AT_REPLAY, 8);
	if (nonce != NULL) {
		memcpy(reply + AT_NONCE, nonce, 32);
	}
	reply[AT_DATA_LENGTH] = (uint8_t)(data_length >> 8);
	reply[AT_DATA_LENGTH + 1] = (uint8_t)data_length;
	if (data_length != 0) {
		memcpy(reply + AT_DATA, data, data_length);
	}
	mic_of(wpa, info & INFO_VERSION, reply, length, reply + AT_MIC);
	*reply_length = length;
}

/* The group key (GTK KDE 00-0f-ac:01) and optional 802.11w IGTK (IGTK KDE 00-0f-ac:09) in message 3 or group rekey. */
static int
group_key(struct lx_wpa *wpa, const uint8_t *data, unsigned length, const uint8_t *counter)
{
	int have_gtk = 0;

	wpa->have_igtk = 0;
	for (unsigned at = 0; at + 2 <= length && at + 2 + data[at + 1] <= length; at += 2 + data[at + 1]) {
		const uint8_t *e = data + at;

		if (e[0] == 0xdd && e[1] == 0) {
			break;				/* (padding from here on) */
		}
		if (e[0] != 0xdd || e[1] < 6 || e[2] != 0x00 || e[3] != 0x0f || e[4] != 0xac) {
			continue;
		}
		if (e[5] == 1 && e[1] >= 6 + 5 && e[1] - 6u <= sizeof(wpa->group)) {
			wpa->group_index = e[6] & 3u;
			wpa->group_length = e[1] - 6u;
			memcpy(wpa->group, e + 8, wpa->group_length);
			memcpy(wpa->group_counter, counter, 8);
			have_gtk = 1;
		} else if (e[5] == 9 && e[1] == 4 + 2 + 6 + 16) {
			unsigned keyidx = (unsigned)e[6] | ((unsigned)e[7] << 8);
			if (keyidx == 4u || keyidx == 5u) {
				wpa->igtk_index = keyidx;
				wpa->igtk_length = 16;
				memcpy(wpa->igtk_ipn, e + 8, 6);
				memcpy(wpa->igtk, e + 14, 16);
				wpa->have_igtk = 1;
			}
		}
	}
	return (have_gtk ? 0 : -1);
}

int
lx_wpa_message(struct lx_wpa *wpa, const unsigned char *message, unsigned length, unsigned char *reply, unsigned *reply_length,
    const char **why)
{
	uint8_t mic[16], data[MESSAGE_MOST];
	unsigned info, body, data_length, difference = 0;
	const char *nothing;

	why = why != NULL ? why : &nothing;
	*why = "";
	*reply_length = 0;
	if (length < 4 || message[1] != 3) {
		return (LX_WPA_NOTHING);
	}
	body = (unsigned)message[2] << 8 | message[3];
	if (length < AT_DATA || 4 + body > length || 4 + body < AT_DATA || 4 + body > MESSAGE_MOST) {
		*why = "its length is not a key message's";
		return (LX_WPA_BAD);
	}
	length = 4 + body;
	info = (unsigned)message[AT_INFO] << 8 | message[AT_INFO + 1];
	data_length = (unsigned)message[AT_DATA_LENGTH] << 8 | message[AT_DATA_LENGTH + 1];
	if (message[AT_KIND] != 2) {
		*why = "it is not an RSN key message (WPA of the first kind?)";
		return (LX_WPA_BAD);
	}
	unsigned desc_ver = info & INFO_VERSION;
	if (desc_ver != 2 && desc_ver != 3 && desc_ver != 0) {
		*why = "its key descriptor is not version 0/2/3 (the network wants another kind of key management)";
		return (LX_WPA_BAD);
	}
	if (AT_DATA + data_length > length) {
		*why = "its key data is longer than the message";
		return (LX_WPA_BAD);
	}

	/* message 1: the access point's nonce, unsigned */
	if ((info & (INFO_PAIRWISE | INFO_ACK | INFO_MIC)) == (INFO_PAIRWISE | INFO_ACK)) {
		memcpy(wpa->peer_nonce, message + AT_NONCE, 32);
		derive(wpa, desc_ver);
		answer(wpa, message, desc_ver | INFO_PAIRWISE | INFO_MIC, wpa->own_nonce, wpa->rsn, wpa->rsn_length, reply, reply_length);
		return (LX_WPA_ANSWER);
	}

	/* everything else is signed, by an access point that has shown it has the key */
	if (!(info & INFO_MIC) || !(info & INFO_ACK)) {
		return (LX_WPA_NOTHING);
	}
	if (!wpa->have_keys) {
		*why = "it is signed, and there has been no message 1 to make the keys from";
		return (LX_WPA_BAD);
	}
	mic_of(wpa, desc_ver, message, length, mic);
	for (unsigned i = 0; i < 16; i++) {
		difference |= mic[i] ^ message[AT_MIC + i];
	}
	if (difference != 0) {
		*why = "its signature is not right (a wrong passphrase gives this)";
		return (LX_WPA_BAD);
	}
	if (wpa->replay_known && memcmp(message + AT_REPLAY, wpa->replay, 8) <= 0) {
		*why = "its counter is not beyond the last one's (a message played again)";
		return (LX_WPA_BAD);
	}
	if ((info & INFO_PAIRWISE) && memcmp(message + AT_NONCE, wpa->peer_nonce, 32) != 0) {
		*why = "its nonce is not message 1's";
		return (LX_WPA_BAD);
	}
	if (!(info & INFO_ENCRYPTED) || aes_unwrap(wpa->kek, message + AT_DATA, data_length, data) != 0) {
		*why = "its key data does not unwrap";
		return (LX_WPA_BAD);
	}
	if (group_key(wpa, data, data_length - 8, message + AT_RSC) != 0) {
		memset(data, 0, sizeof(data));
		*why = "there is no group key in it";
		return (LX_WPA_BAD);
	}
	memset(data, 0, sizeof(data));
	memcpy(wpa->replay, message + AT_REPLAY, 8);
	wpa->replay_known = 1;

	/* message 3 of the four, or message 1 of a new group key */
	if (info & INFO_PAIRWISE) {
		answer(wpa, message, desc_ver | INFO_PAIRWISE | INFO_MIC | INFO_SECURE, NULL, NULL, 0, reply, reply_length);
		return (LX_WPA_KEYS);
	}
	answer(wpa, message, desc_ver | INFO_MIC | INFO_SECURE, NULL, NULL, 0, reply, reply_length);
	return (LX_WPA_GROUP);
}
