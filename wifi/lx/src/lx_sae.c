/*
 * WPA3-SAE (IEEE 802.11-2020 §12.4, Group 19 NIST P-256 / secp256r1) + dynamic RSN IE builder.
 *
 * Pure 32/64-bit integer arithmetic: ZERO floating point, ZERO __uint128_t division (___udivti3),
 * constant-time confirm comparison, zero secret/SSID/passphrase logging.
 */
#ifdef _KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#else
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#endif

#include "lx_wpa.h"
#include "lx_sae.h"

/* ---- 256-bit unsigned integer primitives (8 x 32-bit limbs, little-endian) ------------------------- */

typedef struct {
	uint32_t v[8];
} u256_t;

/* NIST P-256 prime p = 2^256 - 2^224 + 2^192 + 2^96 - 1 */
static const u256_t P256_P = { {
	0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u,
	0x00000000u, 0x00000000u, 0x00000001u, 0xffffffffu,
} };

/* Curve order r = n = 0xffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551 */
static const u256_t P256_N = { {
	0xfc632551u, 0xf3b9cac2u, 0xa7179e84u, 0xbce6faadu,
	0xffffffffu, 0xffffffffu, 0x00000000u, 0xffffffffu,
} };

/* Curve parameter b = 0x5ac635d8aa3a93e7b3ebbd55769886bc651d06b0cc53b0f63bce3c3e27d2604b */
static const u256_t P256_B = { {
	0x27d2604bu, 0x3bce3c3eu, 0xcc53b0f6u, 0x651d06b0u,
	0x769886bcu, 0xb3ebbd55u, 0xaa3a93e7u, 0x5ac635d8u,
} };

/* Generator G = (Gx, Gy) */
static const u256_t P256_GX = { {
	0xd898c296u, 0xf4a13945u, 0x2deb33a0u, 0x77037d81u,
	0x63a440f2u, 0xf8bce6e5u, 0xe12c4247u, 0x6b17d1f2u,
} };

static const u256_t P256_GY = { {
	0x37bf51f5u, 0xcbb64068u, 0x6b315eceu, 0x2bce3357u,
	0x7c0f9e16u, 0x8ee7eb4au, 0xfe1a7f9bu, 0x4fe342e2u,
} };

/* Constant Z = -10 mod p for RFC 9380 SSWU map on P-256 */
static const u256_t P256_Z = { {
	0xfffffff5u, 0xffffffffu, 0xffffffffu, 0x00000000u,
	0x00000000u, 0x00000000u, 0x00000001u, 0xffffffffu,
} };

/* (p + 1) / 4 = 0x3fffffffc0000000400000000000000000000000400000000000000000000000 */
static const u256_t P256_SQRT_EXP = { {
	0x00000000u, 0x00000000u, 0x40000000u, 0x00000000u,
	0x00000000u, 0x40000000u, 0xc0000000u, 0x3fffffffu,
} };

/* p - 2 for Fermat inversion a^(p-2) mod p */
static const u256_t P256_P_MINUS_2 = { {
	0xfffffffdu, 0xffffffffu, 0xffffffffu, 0x00000000u,
	0x00000000u, 0x00000000u, 0x00000001u, 0xffffffffu,
} };

static void u256_zero(u256_t *a) { memset(a, 0, sizeof(*a)); }

static bool
u256_is_zero(const u256_t *a)
{
	uint32_t acc = 0;
	for (unsigned i = 0; i < 8; i++) acc |= a->v[i];
	return (acc == 0);
}

static bool
u256_is_one(const u256_t *a)
{
	uint32_t acc = a->v[0] ^ 1u;
	for (unsigned i = 1; i < 8; i++) acc |= a->v[i];
	return (acc == 0);
}

static int
u256_cmp(const u256_t *a, const u256_t *b)
{
	for (int i = 7; i >= 0; i--)
		if (a->v[i] != b->v[i]) return (a->v[i] > b->v[i] ? 1 : -1);
	return (0);
}

static void
u256_from_be(u256_t *out, const uint8_t in[32])
{
	for (unsigned i = 0; i < 8; i++) {
		const uint8_t *p = in + 4u * (7u - i);
		out->v[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
	}
}

static void
u256_to_be(uint8_t out[32], const u256_t *in)
{
	for (unsigned i = 0; i < 8; i++) {
		uint32_t w = in->v[7u - i];
		out[4u * i] = (uint8_t)(w >> 24); out[4u * i + 1u] = (uint8_t)(w >> 16);
		out[4u * i + 2u] = (uint8_t)(w >> 8); out[4u * i + 3u] = (uint8_t)w;
	}
}

static uint32_t
u256_add_raw(u256_t *r, const u256_t *a, const u256_t *b)
{
	uint64_t carry = 0;
	for (unsigned i = 0; i < 8; i++) {
		uint64_t sum = (uint64_t)a->v[i] + b->v[i] + carry;
		r->v[i] = (uint32_t)sum;
		carry = sum >> 32;
	}
	return ((uint32_t)carry);
}

static uint32_t
u256_sub_raw(u256_t *r, const u256_t *a, const u256_t *b)
{
	uint64_t borrow = 0;
	for (unsigned i = 0; i < 8; i++) {
		uint64_t diff = (uint64_t)a->v[i] - b->v[i] - borrow;
		r->v[i] = (uint32_t)diff;
		borrow = (diff >> 63) & 1u;
	}
	return ((uint32_t)borrow);
}

/* ---- Field arithmetic modulo P256_P ---------------------------------------------------------------- */

static void
fp_add(u256_t *r, const u256_t *a, const u256_t *b)
{
	u256_t t;
	if (u256_add_raw(&t, a, b) != 0 || u256_cmp(&t, &P256_P) >= 0) u256_sub_raw(&t, &t, &P256_P);
	*r = t;
}

static void
fp_sub(u256_t *r, const u256_t *a, const u256_t *b)
{
	u256_t t;
	if (u256_sub_raw(&t, a, b) != 0) u256_add_raw(&t, &t, &P256_P);
	*r = t;
}

static void
fp_neg(u256_t *r, const u256_t *a)
{
	if (u256_is_zero(a)) { u256_zero(r); return; }
	u256_sub_raw(r, &P256_P, a);
}

/*
 * Fast NIST P-256 reduction (FIPS 186-4 §D.2.3) of a 512-bit product c[0..15] (little-endian 32-bit limbs).
 * Uses signed 64-bit accumulators per limb with zero division.
 */
static void
fp_reduce512(u256_t *r, const uint32_t c[16])
{
	int64_t acc[8];
	int64_t carry;
	u256_t out;

	/*
	 * s1 = (c7,  c6,  c5,  c4,  c3,  c2,  c1,  c0)
	 * s2 = (c15, c14, c13, c12, c11, 0,   0,   0)   * 2
	 * s3 = (0,   c15, c14, c13, c12, 0,   0,   0)   * 2
	 * s4 = (c15, c14, 0,   0,   0,   c10, c9,  c8)
	 * s5 = (c8,  c13, c15, c14, c13, c11, c10, c9)
	 * s6 = (c10, c8,  0,   0,   0,   c13, c12, c11) -
	 * s7 = (c11, c9,  0,   0,   c15, c14, c13, c12) -
	 * s8 = (c12, 0,   c10, c9,  c8,  c15, c14, c13) -
	 * s9 = (c13, 0,   c11, c10, c9,  0,   c15, c14) -
	 */
	acc[0] = (int64_t)c[0] + c[8] + c[9] - c[11] - c[12] - c[13] - c[14];
	acc[1] = (int64_t)c[1] + c[9] + c[10] - c[12] - c[13] - c[14] - c[15];
	acc[2] = (int64_t)c[2] + c[10] + c[11] - c[13] - c[14] - c[15];
	acc[3] = (int64_t)c[3] + 2LL * c[11] + 2LL * c[12] + c[13] - c[15] - c[8] - c[9];
	acc[4] = (int64_t)c[4] + 2LL * c[12] + 2LL * c[13] + c[14] - c[9] - c[10];
	acc[5] = (int64_t)c[5] + 2LL * c[13] + 2LL * c[14] + c[15] - c[10] - c[11];
	acc[6] = (int64_t)c[6] + 2LL * c[14] + 2LL * c[15] + c[14] + c[13] - c[8] - c[9];
	acc[7] = (int64_t)c[7] + 2LL * c[15] + c[15] + c[8] - c[10] - c[11] - c[12] - c[13];

	carry = 0;
	for (unsigned i = 0; i < 8; i++) {
		int64_t v = acc[i] + carry;
		out.v[i] = (uint32_t)(v & 0xffffffffLL);
		carry = v >> 32;
	}
	/* Reduce small signed carry in [-4, +6] using p */
	while (carry > 0) {
		carry -= (int64_t)u256_sub_raw(&out, &out, &P256_P);
	}
	while (carry < 0) {
		carry += (int64_t)u256_add_raw(&out, &out, &P256_P);
	}
	if (u256_cmp(&out, &P256_P) >= 0) {
		u256_sub_raw(&out, &out, &P256_P);
	}
	*r = out;
}

static void
fp_mul(u256_t *r, const u256_t *a, const u256_t *b)
{
	uint32_t prod[16];

	memset(prod, 0, sizeof(prod));
	for (unsigned i = 0; i < 8; i++) {
		uint64_t carry = 0;
		for (unsigned j = 0; j < 8; j++) {
			uint64_t cur = (uint64_t)a->v[i] * b->v[j] + prod[i + j] + carry;
			prod[i + j] = (uint32_t)cur;
			carry = cur >> 32;
		}
		prod[i + 8] = (uint32_t)carry;
	}
	fp_reduce512(r, prod);
}

static void
fp_sqr(u256_t *r, const u256_t *a) { fp_mul(r, a, a); }

static void
fp_pow(u256_t *r, const u256_t *base, const u256_t *exp)
{
	u256_t res, b = *base;

	u256_zero(&res);
	res.v[0] = 1u;
	for (int i = 7; i >= 0; i--) {
		for (int bit = 31; bit >= 0; bit--) {
			fp_sqr(&res, &res);
			if (((exp->v[i] >> bit) & 1u) != 0) fp_mul(&res, &res, &b);
		}
	}
	*r = res;
}

static void
fp_inv(u256_t *r, const u256_t *a) { fp_pow(r, a, &P256_P_MINUS_2); }

/* Compute sqrt(a) mod p; returns true iff `a` is a quadratic residue mod p. */
static bool
fp_sqrt(u256_t *r, const u256_t *a)
{
	u256_t cand, check;

	fp_pow(&cand, a, &P256_SQRT_EXP);
	fp_sqr(&check, &cand);
	if (u256_cmp(&check, a) != 0) return (false);
	*r = cand;
	return (true);
}

/* ---- Modular arithmetic modulo group order P256_N -------------------------------------------------- */

static void
fn_add(u256_t *r, const u256_t *a, const u256_t *b)
{
	u256_t t;
	uint32_t carry = u256_add_raw(&t, a, b);

	if (carry != 0 || u256_cmp(&t, &P256_N) >= 0) {
		u256_sub_raw(&t, &t, &P256_N);
	}
	*r = t;
}

/* Shift-and-subtract reduction of an arbitrary big-endian byte string mod `mod` (zero division). */
static void
u256_mod_be(u256_t *r, const uint8_t *bytes, unsigned len, const u256_t *mod)
{
	u256_t acc;

	u256_zero(&acc);
	for (unsigned i = 0; i < len; i++) {
		uint8_t byte = bytes[i];
		for (int bit = 7; bit >= 0; bit--) {
			uint32_t carry = (uint32_t)((byte >> bit) & 1u);
			for (unsigned w = 0; w < 8; w++) {
				uint32_t next = acc.v[w] >> 31;
				acc.v[w] = (acc.v[w] << 1) | carry;
				carry = next;
			}
			if (carry != 0 || u256_cmp(&acc, mod) >= 0) {
				u256_sub_raw(&acc, &acc, mod);
			}
		}
	}
	*r = acc;
}

/* ---- Elliptic curve P-256 point arithmetic (Jacobian coordinates) ---------------------------------- */

struct p256_jac {
	u256_t x;
	u256_t y;
	u256_t z;
	bool   inf;
};

struct p256_aff {
	u256_t x;
	u256_t y;
	bool   inf;
};

static void
sae_rhs(u256_t *rhs, const u256_t *x)
{
	u256_t x2, x3, three_x;
	fp_sqr(&x2, x);
	fp_mul(&x3, &x2, x);
	fp_add(&three_x, x, x);
	fp_add(&three_x, &three_x, x);
	fp_sub(rhs, &x3, &three_x);
	fp_add(rhs, rhs, &P256_B);
}

/* Check y^2 == x^3 - 3x + b (mod p) with 0 <= x, y < p (and not both zero). */
static bool
p256_aff_valid(const struct p256_aff *pt)
{
	u256_t lhs, rhs;

	if (pt->inf || u256_cmp(&pt->x, &P256_P) >= 0 || u256_cmp(&pt->y, &P256_P) >= 0) return (false);
	fp_sqr(&lhs, &pt->y);
	sae_rhs(&rhs, &pt->x);
	return (u256_cmp(&lhs, &rhs) == 0);
}

/* Jacobian point doubling for a = -3 (P-256). */
static void
p256_jac_double(struct p256_jac *r, const struct p256_jac *p)
{
	u256_t delta, gamma, beta, alpha, t1, t2, x3, y3, z3;

	if (p->inf || u256_is_zero(&p->y)) {
		r->inf = true;
		return;
	}
	/* delta = Z1^2, gamma = Y1^2, beta = X1 * gamma */
	fp_sqr(&delta, &p->z);
	fp_sqr(&gamma, &p->y);
	fp_mul(&beta, &p->x, &gamma);
	/* alpha = 3 * (X1 - delta) * (X1 + delta) */
	fp_sub(&t1, &p->x, &delta);
	fp_add(&t2, &p->x, &delta);
	fp_mul(&alpha, &t1, &t2);
	fp_add(&t1, &alpha, &alpha);
	fp_add(&alpha, &t1, &alpha);
	/* X3 = alpha^2 - 8 * beta */
	fp_sqr(&x3, &alpha);
	fp_add(&t1, &beta, &beta);		/* 2*beta */
	fp_add(&t1, &t1, &t1);			/* 4*beta */
	fp_add(&t2, &t1, &t1);			/* 8*beta */
	fp_sub(&x3, &x3, &t2);
	/* Z3 = (Y1 + Z1)^2 - gamma - delta */
	fp_add(&t2, &p->y, &p->z);
	fp_sqr(&z3, &t2);
	fp_sub(&z3, &z3, &gamma);
	fp_sub(&z3, &z3, &delta);
	/* Y3 = alpha * (4*beta - X3) - 8 * gamma^2 */
	fp_sub(&t1, &t1, &x3);			/* 4*beta - X3 */
	fp_mul(&y3, &alpha, &t1);
	fp_sqr(&t2, &gamma);			/* gamma^2 */
	fp_add(&t2, &t2, &t2);			/* 2*gamma^2 */
	fp_add(&t2, &t2, &t2);			/* 4*gamma^2 */
	fp_add(&t2, &t2, &t2);			/* 8*gamma^2 */
	fp_sub(&y3, &y3, &t2);

	r->x = x3;
	r->y = y3;
	r->z = z3;
	r->inf = false;
}

/* Complete Jacobian point addition handling infinity, P == Q, and P == -Q. */
static void
p256_jac_add(struct p256_jac *r, const struct p256_jac *p, const struct p256_jac *q)
{
	u256_t z1z1, z2z2, u1, u2, s1, s2, h, i, j, rr, v, t1, t2, x3, y3, z3;

	if (p->inf) {
		*r = *q;
		return;
	}
	if (q->inf) {
		*r = *p;
		return;
	}
	fp_sqr(&z1z1, &p->z);
	fp_sqr(&z2z2, &q->z);
	fp_mul(&u1, &p->x, &z2z2);
	fp_mul(&u2, &q->x, &z1z1);
	fp_mul(&t1, &q->z, &z2z2);
	fp_mul(&s1, &p->y, &t1);
	fp_mul(&t2, &p->z, &z1z1);
	fp_mul(&s2, &q->y, &t2);
	if (u256_cmp(&u1, &u2) == 0) {
		if (u256_cmp(&s1, &s2) == 0) {
			p256_jac_double(r, p);
		} else {
			r->inf = true;
		}
		return;
	}
	fp_sub(&h, &u2, &u1);
	fp_add(&t1, &h, &h);
	fp_sqr(&i, &t1);			/* I = (2*H)^2 */
	fp_mul(&j, &h, &i);			/* J = H * I */
	fp_sub(&t1, &s2, &s1);
	fp_add(&rr, &t1, &t1);			/* r = 2 * (S2 - S1) */
	fp_mul(&v, &u1, &i);			/* V = U1 * I */
	/* X3 = r^2 - J - 2*V */
	fp_sqr(&x3, &rr);
	fp_sub(&x3, &x3, &j);
	fp_sub(&x3, &x3, &v);
	fp_sub(&x3, &x3, &v);
	/* Y3 = r * (V - X3) - 2 * S1 * J */
	fp_sub(&t1, &v, &x3);
	fp_mul(&y3, &rr, &t1);
	fp_mul(&t2, &s1, &j);
	fp_sub(&y3, &y3, &t2);
	fp_sub(&y3, &y3, &t2);
	/* Z3 = ((Z1 + Z2)^2 - Z1Z1 - Z2Z2) * H */
	fp_add(&t1, &p->z, &q->z);
	fp_sqr(&t2, &t1);
	fp_sub(&t2, &t2, &z1z1);
	fp_sub(&t2, &t2, &z2z2);
	fp_mul(&z3, &t2, &h);

	r->x = x3;
	r->y = y3;
	r->z = z3;
	r->inf = false;
}

static bool
p256_jac_to_aff(struct p256_aff *out, const struct p256_jac *p)
{
	u256_t zinv, zinv2, zinv3;

	if (p->inf || u256_is_zero(&p->z)) {
		out->inf = true;
		return (false);
	}
	fp_inv(&zinv, &p->z);
	fp_sqr(&zinv2, &zinv);
	fp_mul(&zinv3, &zinv2, &zinv);
	fp_mul(&out->x, &p->x, &zinv2);
	fp_mul(&out->y, &p->y, &zinv3);
	out->inf = false;
	return (true);
}

static void
p256_aff_to_jac(struct p256_jac *out, const struct p256_aff *p)
{
	if (p->inf) {
		out->inf = true;
		return;
	}
	out->x = p->x;
	out->y = p->y;
	u256_zero(&out->z);
	out->z.v[0] = 1u;
	out->inf = false;
}

static bool
p256_scalar_mul(struct p256_aff *out, const u256_t *k, const struct p256_aff *base)
{
	struct p256_jac acc, pt;

	acc.inf = true;
	p256_aff_to_jac(&pt, base);
	if (pt.inf || u256_is_zero(k)) {
		out->inf = true;
		return (false);
	}
	for (int i = 7; i >= 0; i--) {
		for (int bit = 31; bit >= 0; bit--) {
			if (!acc.inf) {
				p256_jac_double(&acc, &acc);
			}
			if (((k->v[i] >> bit) & 1u) != 0) {
				p256_jac_add(&acc, &acc, &pt);
			}
		}
	}
	return (p256_jac_to_aff(out, &acc));
}

static bool
p256_aff_add(struct p256_aff *out, const struct p256_aff *p, const struct p256_aff *q)
{
	struct p256_jac jp, jq, jr;

	p256_aff_to_jac(&jp, p);
	p256_aff_to_jac(&jq, q);
	p256_jac_add(&jr, &jp, &jq);
	return (p256_jac_to_aff(out, &jr));
}

static void
p256_aff_neg(struct p256_aff *out, const struct p256_aff *p)
{
	*out = *p;
	if (!p->inf) {
		fp_neg(&out->y, &p->y);
	}
}

bool
lx_p256_point_on_curve(const uint8_t x[32], const uint8_t y[32])
{
	struct p256_aff pt;

	u256_from_be(&pt.x, x);
	u256_from_be(&pt.y, y);
	pt.inf = false;
	return (p256_aff_valid(&pt));
}

bool
lx_p256_scalar_mul_base(const uint8_t k[32], uint8_t out_x[32], uint8_t out_y[32])
{
	struct p256_aff g = { .x = P256_GX, .y = P256_GY, .inf = false };
	struct p256_aff res;
	u256_t scalar;

	u256_from_be(&scalar, k);
	if (!p256_scalar_mul(&res, &scalar, &g) || res.inf) {
		return (false);
	}
	u256_to_be(out_x, &res.x);
	u256_to_be(out_y, &res.y);
	return (true);
}

/* ---- SAE PWE derivation: Hunting-and-Pecking (§12.4.4.2.2) & H2E (§12.4.4.2.3 / RFC 9380) ---------- */

static void
sae_ordered_macs(const uint8_t a[6], const uint8_t b[6], uint8_t out[12])
{
	if (memcmp(a, b, 6) >= 0) {
		memcpy(out, a, 6);
		memcpy(out + 6, b, 6);
	} else {
		memcpy(out, b, 6);
		memcpy(out + 6, a, 6);
	}
}

/* IEEE 802.11-2020 §12.4.4.2.2 Hunting-and-Pecking PWE derivation for Group 19. */
static int
sae_derive_pwe_hp(const uint8_t own_mac[6], const uint8_t peer_mac[6],
    const uint8_t *passphrase, unsigned passphrase_len, struct p256_aff *pwe)
{
	uint8_t prime_be[32], addrs[12];
	bool found = false;

	u256_to_be(prime_be, &P256_P);
	sae_ordered_macs(own_mac, peer_mac, addrs);
	/* Run at least 40 iterations for basic timing hygiene, up to 255 if unlucky. */
	for (unsigned counter = 1; counter <= 255 && (!found || counter <= 40); counter++) {
		uint8_t ctr_byte = (uint8_t)counter;
		uint8_t seed[32], pwd_value[32];
		const uint8_t *pieces[2] = { passphrase, &ctr_byte };
		const unsigned lengths[2] = { passphrase_len, 1 };
		u256_t x, rhs, y;

		lx_wpa_hmac_sha256(addrs, sizeof(addrs), pieces, lengths, 2, seed);
		lx_wpa_kdf_sha256(seed, sizeof(seed), "SAE Hunting and Pecking",
		    prime_be, sizeof(prime_be), pwd_value, sizeof(pwd_value));
		u256_from_be(&x, pwd_value);
		if (u256_cmp(&x, &P256_P) >= 0) continue;
		sae_rhs(&rhs, &x);
		if (fp_sqrt(&y, &rhs)) {
			/* Parity of y must match LSB of seed[31] (save_lsb). */
			if ((y.v[0] & 1u) != (seed[31] & 1u)) {
				fp_neg(&y, &y);
			}
			if (!found) {
				pwe->x = x;
				pwe->y = y;
				pwe->inf = false;
				found = true;
			}
		}
		memset(seed, 0, sizeof(seed));
		memset(pwd_value, 0, sizeof(pwd_value));
	}
	return (found && p256_aff_valid(pwe) ? 0 : -1);
}

/*
 * Simplified SWU map_to_curve_simple_swu for NIST P-256 (RFC 9380 §6.6.2, a = -3, b = P256_B, Z = -10).
 * Guaranteed to output a valid point on P-256 for any field element u in [0, p-1].
 */
static bool
sae_sswu_p256(const u256_t *u, struct p256_aff *out)
{
	u256_t u2, zu2, z2u4, tv1, x1, gx1, x2, gx2, y;
	u256_t three, inv_three, x, t1;

	/* a = -3; -b / a = b / 3 */
	u256_zero(&three);
	three.v[0] = 3u;
	fp_inv(&inv_three, &three);

	/* tv1 = (Z^2 * u^4 + Z * u^2)^-1; if denominator == 0, x1 = b / (Z * a) = -b / (3 * Z) */
	fp_sqr(&u2, u);
	fp_mul(&zu2, &P256_Z, &u2);
	fp_sqr(&z2u4, &zu2);
	fp_add(&tv1, &z2u4, &zu2);
	if (u256_is_zero(&tv1)) {
		u256_t za, inv_za;
		fp_mul(&za, &P256_Z, &three);
		fp_neg(&za, &za);		/* Z * (-3) */
		fp_inv(&inv_za, &za);
		fp_mul(&x1, &P256_B, &inv_za);
	} else {
		u256_t one, inv_tv1, one_plus;
		u256_zero(&one);
		one.v[0] = 1u;
		fp_inv(&inv_tv1, &tv1);
		fp_add(&one_plus, &one, &inv_tv1);
		/* (-b / a) * (1 + inv_tv1) = (b / 3) * (1 + inv_tv1) */
		fp_mul(&t1, &P256_B, &inv_three);
		fp_mul(&x1, &t1, &one_plus);
	}

	sae_rhs(&gx1, &x1);
	fp_mul(&x2, &zu2, &x1);
	sae_rhs(&gx2, &x2);

	if (fp_sqrt(&y, &gx1)) {
		x = x1;
	} else if (fp_sqrt(&y, &gx2)) {
		x = x2;
	} else {
		return (false);
	}
	/* RFC 9380 / IEEE 802.11 §12.4.4.2.3: sign(y) == sign(u) (LSB parity). */
	if ((y.v[0] & 1u) != (u->v[0] & 1u)) {
		fp_neg(&y, &y);
	}
	out->x = x;
	out->y = y;
	out->inf = false;
	return (p256_aff_valid(out));
}

/*
 * IEEE 802.11-2020 §12.4.4.2.3 Hash-to-Element (H2E) PT derivation for Group 19 (NIST P-256).
 *   pwd_seed = HKDF-Extract(salt = SSID, IKM = passphrase) = HMAC-SHA256(SSID, passphrase)
 *   pwd_value = HKDF-Expand(pwd_seed, "SAE Hash to Element u1 P1", 48) -> u1 = pwd_value mod p
 *   pwd_value2 = HKDF-Expand(pwd_seed, "SAE Hash to Element u2 P2", 48) -> u2 = pwd_value2 mod p
 *   PT = SSWU(u1) + SSWU(u2)
 */
static void
hkdf_expand_sha256(const uint8_t prk[32], const char *info, uint8_t *out, unsigned out_len)
{
	unsigned info_len = 0;
	uint8_t prev[32];
	unsigned prev_len = 0;

	while (info[info_len] != '\0') {
		info_len++;
	}
	for (unsigned at = 0, ctr = 1; at < out_len; ctr++) {
		uint8_t c = (uint8_t)ctr;
		const uint8_t *pieces[3] = { prev, (const uint8_t *)info, &c };
		const unsigned lengths[3] = { prev_len, info_len, 1 };
		uint8_t t[32];
		unsigned take = out_len - at < 32 ? out_len - at : 32;

		lx_wpa_hmac_sha256(prk, 32, pieces, lengths, 3, t);
		memcpy(out + at, t, take);
		memcpy(prev, t, 32);
		prev_len = 32;
		at += take;
		memset(t, 0, sizeof(t));
	}
	memset(prev, 0, sizeof(prev));
}

static int
sae_derive_pt_h2e(const uint8_t *ssid, unsigned ssid_len,
    const uint8_t *passphrase, unsigned passphrase_len, struct p256_aff *pt)
{
	uint8_t pt_seed[32], val1[48], val2[48];
	const uint8_t *ikm[1] = { passphrase };
	const unsigned ikm_len[1] = { passphrase_len };
	u256_t u1, u2;
	struct p256_aff p1, p2;

	lx_wpa_hmac_sha256(ssid, ssid_len, ikm, ikm_len, 1, pt_seed);
	hkdf_expand_sha256(pt_seed, "SAE Hash to Element u1 P1", val1, sizeof(val1));
	hkdf_expand_sha256(pt_seed, "SAE Hash to Element u2 P2", val2, sizeof(val2));
	u256_mod_be(&u1, val1, sizeof(val1), &P256_P);
	u256_mod_be(&u2, val2, sizeof(val2), &P256_P);
	memset(pt_seed, 0, sizeof(pt_seed));
	memset(val1, 0, sizeof(val1));
	memset(val2, 0, sizeof(val2));
	if (!sae_sswu_p256(&u1, &p1) || !sae_sswu_p256(&u2, &p2) || !p256_aff_add(pt, &p1, &p2)) {
		return (-1);
	}
	return (p256_aff_valid(pt) ? 0 : -1);
}

/*
 * Bind H2E PT to the peer MAC pair per IEEE 802.11-2020 §12.4.4.3.2 / §12.4.5.2:
 *   val = (HKDF-Extract(0^32, max(A1,A2) || min(A1,A2)) mod (r - 1)) + 1; PWE = val * PT
 */
static int
sae_bind_h2e_pwe(const uint8_t own_mac[6], const uint8_t peer_mac[6],
    const struct p256_aff *pt, struct p256_aff *pwe)
{
	static const uint8_t zero_salt[32] = { 0 };
	uint8_t addrs[12], prk[32];
	const uint8_t *pieces[1] = { addrs };
	const unsigned lengths[1] = { sizeof(addrs) };
	u256_t r_minus_1, one, val;

	sae_ordered_macs(own_mac, peer_mac, addrs);
	lx_wpa_hmac_sha256(zero_salt, sizeof(zero_salt), pieces, lengths, 1, prk);
	u256_zero(&one);
	one.v[0] = 1u;
	u256_sub_raw(&r_minus_1, &P256_N, &one);
	u256_mod_be(&val, prk, sizeof(prk), &r_minus_1);
	u256_add_raw(&val, &val, &one);
	memset(prk, 0, sizeof(prk));
	return (p256_scalar_mul(pwe, &val, pt) && p256_aff_valid(pwe) ? 0 : -1);
}

/* ---- SAE state machine: init, commit, process_commit, confirm -------------------------------------- */

static bool
sae_scalar_valid(const u256_t *s)
{
	return (!u256_is_zero(s) && !u256_is_one(s) && u256_cmp(s, &P256_N) < 0);
}

static void
sae_entropy_to_secret(const uint8_t entropy[32], u256_t *out)
{
	u256_t range, two;

	/* Map arbitrary 32 bytes into [2, r - 1] cleanly without division. */
	u256_zero(&two);
	two.v[0] = 2u;
	u256_sub_raw(&range, &P256_N, &two);
	u256_mod_be(out, entropy, 32, &range);
	u256_add_raw(out, out, &two);
}

int
lx_sae_init(struct lx_sae *sae, const uint8_t own_mac[6], const uint8_t peer_mac[6],
    const uint8_t *ssid, unsigned ssid_len, const uint8_t *passphrase, unsigned passphrase_len,
    bool h2e)
{
	struct p256_aff pwe, pt;

	if (sae == NULL || passphrase == NULL || passphrase_len == 0 || ssid == NULL || ssid_len == 0) return (-1);
	memset(sae, 0, sizeof(*sae));
	memcpy(sae->own_mac, own_mac, 6);
	memcpy(sae->peer_mac, peer_mac, 6);
	sae->h2e = h2e;
	if (h2e) {
		if (sae_derive_pt_h2e(ssid, ssid_len, passphrase, passphrase_len, &pt) != 0 ||
		    sae_bind_h2e_pwe(own_mac, peer_mac, &pt, &pwe) != 0) return (-1);
	} else if (sae_derive_pwe_hp(own_mac, peer_mac, passphrase, passphrase_len, &pwe) != 0) {
		return (-1);
	}
	u256_to_be(sae->pwe_x, &pwe.x);
	u256_to_be(sae->pwe_y, &pwe.y);
	return (0);
}

unsigned
lx_sae_format_commit(const struct lx_sae *sae, uint8_t *out, unsigned out_cap)
{
	unsigned need;
	uint16_t status;

	if (sae == NULL || !sae->ready || out == NULL || sae->token_len > sizeof(sae->token)) return (0);
	need = 8u + 96u + (sae->token_len != 0 ? sae->token_len + (sae->h2e ? 3u : 0u) : 0u);
	if (out_cap < need) return (0);
	status = sae->h2e ? LX_SAE_STATUS_H2E : LX_SAE_STATUS_SUCCESS;
	out[0] = (uint8_t)LX_SAE_AUTH_ALG; out[1] = 0;
	out[2] = (uint8_t)LX_SAE_SEQ_COMMIT; out[3] = 0;
	out[4] = (uint8_t)(status & 0xffu); out[5] = (uint8_t)(status >> 8);
	out[6] = (uint8_t)LX_SAE_GROUP_19; out[7] = 0;
	if (sae->h2e) {
		/* IEEE 802.11-2020 §12.4.7.4: H2E puts Anti-Clogging Token Container (EID 255 / Ext 93) AFTER element. */
		memcpy(out + 8, sae->own_scalar, 32);
		memcpy(out + 40, sae->own_elem_x, 32);
		memcpy(out + 72, sae->own_elem_y, 32);
		if (sae->token_len != 0) {
			out[104] = 0xff; out[105] = (uint8_t)(1u + sae->token_len); out[106] = 0x5d;
			memcpy(out + 107, sae->token, sae->token_len);
		}
	} else {
		if (sae->token_len != 0) memcpy(out + 8, sae->token, sae->token_len);
		memcpy(out + 8 + sae->token_len, sae->own_scalar, 32);
		memcpy(out + 40 + sae->token_len, sae->own_elem_x, 32);
		memcpy(out + 72 + sae->token_len, sae->own_elem_y, 32);
	}
	return (need);
}

unsigned
lx_sae_build_commit(struct lx_sae *sae, const uint8_t entropy[64], uint8_t *out, unsigned out_cap)
{
	struct p256_aff pwe, elem, neg_elem;
	u256_t r_val, m_val, scalar;

	if (sae == NULL || entropy == NULL) {
		return (0);
	}
	u256_from_be(&pwe.x, sae->pwe_x);
	u256_from_be(&pwe.y, sae->pwe_y);
	pwe.inf = false;
	if (!p256_aff_valid(&pwe)) {
		return (0);
	}
	sae_entropy_to_secret(entropy, &r_val);
	sae_entropy_to_secret(entropy + 32, &m_val);
	fn_add(&scalar, &r_val, &m_val);
	if (!sae_scalar_valid(&scalar)) {
		/* Avoid the 2^-256 edge case where (rand + mask) mod r is 0 or 1. */
		u256_t two;
		u256_zero(&two);
		two.v[0] = 2u;
		fn_add(&r_val, &r_val, &two);
		fn_add(&scalar, &r_val, &m_val);
	}
	if (!p256_scalar_mul(&elem, &m_val, &pwe)) {
		return (0);
	}
	p256_aff_neg(&neg_elem, &elem);
	u256_to_be(sae->rand, &r_val);
	u256_to_be(sae->mask, &m_val);
	u256_to_be(sae->own_scalar, &scalar);
	u256_to_be(sae->own_elem_x, &neg_elem.x);
	u256_to_be(sae->own_elem_y, &neg_elem.y);
	sae->ready = true;
	return (lx_sae_format_commit(sae, out, out_cap));
}

int
lx_sae_process_commit(struct lx_sae *sae, const uint8_t *body, unsigned body_len)
{
	uint16_t alg, seq, status, group;
	struct p256_aff pwe, peer_elem, sp, k_pt, sum_pt;
	u256_t peer_s, rand_s, own_s, pmkid_s;
	uint8_t k_x[32], zero_key[32], keyseed[32], kck_pmk[64], ctx[32];

	if (sae == NULL || !sae->ready || body == NULL || body_len < 8) {
		return (-1);
	}
	alg = (uint16_t)(body[0] | ((uint16_t)body[1] << 8));
	seq = (uint16_t)(body[2] | ((uint16_t)body[3] << 8));
	status = (uint16_t)(body[4] | ((uint16_t)body[5] << 8));
	group = (uint16_t)(body[6] | ((uint16_t)body[7] << 8));
	if (alg != LX_SAE_AUTH_ALG || seq != LX_SAE_SEQ_COMMIT || group != LX_SAE_GROUP_19) {
		return (-1);
	}
	if (status == LX_SAE_STATUS_ANTI_CLOGGING) {
		const uint8_t *tok = body + 8;
		unsigned tlen = body_len - 8u;
		if (sae->h2e && tlen >= 3u && tok[0] == 0xff && tok[2] == 0x5d) {
			if (tok[1] < 2u || (unsigned)tok[1] + 2u > tlen) return (-1);
			tlen = (unsigned)tok[1] - 1u;
			tok += 3;
		}
		if (tlen == 0 || tlen > sizeof(sae->token)) return (-1);
		memcpy(sae->token, tok, tlen);
		sae->token_len = tlen;
		return ((int)LX_SAE_STATUS_ANTI_CLOGGING);
	}
	if ((sae->h2e && status != LX_SAE_STATUS_H2E) || (!sae->h2e && status != LX_SAE_STATUS_SUCCESS)) {
		return (-1);
	}
	/* Commit payload after auth hdr (6) + group (2): scalar (32) + element X (32) + element Y (32). */
	if (body_len < 8u + 32u + 64u) {
		return (-1);
	}
	u256_from_be(&peer_s, body + 8);
	u256_from_be(&peer_elem.x, body + 8 + 32);
	u256_from_be(&peer_elem.y, body + 8 + 64);
	peer_elem.inf = false;
	if (!sae_scalar_valid(&peer_s) || !p256_aff_valid(&peer_elem)) {
		return (-1);
	}
	/* Reject reflection of our own commit (scalar and element identical). */
	if (memcmp(body + 8, sae->own_scalar, 32) == 0 &&
	    memcmp(body + 8 + 32, sae->own_elem_x, 32) == 0 &&
	    memcmp(body + 8 + 64, sae->own_elem_y, 32) == 0) {
		return (-1);
	}
	u256_from_be(&pwe.x, sae->pwe_x);
	u256_from_be(&pwe.y, sae->pwe_y);
	pwe.inf = false;
	u256_from_be(&rand_s, sae->rand);
	/* K = rand * (peer_scalar * PWE + peer_element) */
	if (!p256_scalar_mul(&sp, &peer_s, &pwe) ||
	    !p256_aff_add(&sum_pt, &sp, &peer_elem) ||
	    !p256_scalar_mul(&k_pt, &rand_s, &sum_pt) ||
	    k_pt.inf) {
		return (-1);
	}
	u256_to_be(k_x, &k_pt.x);
	memcpy(sae->peer_scalar, body + 8, 32);
	memcpy(sae->peer_elem_x, body + 8 + 32, 32);
	memcpy(sae->peer_elem_y, body + 8 + 64, 32);

	/*
	 * IEEE 802.11-2020 §12.4.4.2.1:
	 *   keyseed = HMAC-SHA256(0^32, K.x)
	 *   context = (own_scalar + peer_scalar) mod r
	 *   KCK || PMK = KDF-SHA256-512(keyseed, "SAE KCK and PMK", context)
	 *   PMKID = context[:16]  (per IEEE 802.11-2020 §12.4.5.4: first 128 bits of (s1 + s2) mod r)
	 */
	memset(zero_key, 0, sizeof(zero_key));
	{
		const uint8_t *pieces[1] = { k_x };
		const unsigned lengths[1] = { sizeof(k_x) };
		lx_wpa_hmac_sha256(zero_key, sizeof(zero_key), pieces, lengths, 1, keyseed);
	}
	u256_from_be(&own_s, sae->own_scalar);
	fn_add(&pmkid_s, &own_s, &peer_s);
	u256_to_be(ctx, &pmkid_s);
	lx_wpa_kdf_sha256(keyseed, sizeof(keyseed), "SAE KCK and PMK", ctx, sizeof(ctx), kck_pmk, sizeof(kck_pmk));
	memcpy(sae->kck, kck_pmk, 32);
	memcpy(sae->pmk, kck_pmk + 32, 32);
	memcpy(sae->pmkid, ctx, 16);
	sae->keys_derived = true;

	memset(k_x, 0, sizeof(k_x));
	memset(keyseed, 0, sizeof(keyseed));
	memset(kck_pmk, 0, sizeof(kck_pmk));
	return (0);
}

static void
sae_compute_confirm(const uint8_t kck[32], uint16_t send_confirm,
    const uint8_t s1[32], const uint8_t e1_x[32], const uint8_t e1_y[32],
    const uint8_t s2[32], const uint8_t e2_x[32], const uint8_t e2_y[32],
    uint8_t confirm[32])
{
	uint8_t sc_le[2] = { (uint8_t)(send_confirm & 0xffu), (uint8_t)(send_confirm >> 8) };
	const uint8_t *pieces[7] = { sc_le, s1, e1_x, e1_y, s2, e2_x, e2_y };
	const unsigned lengths[7] = { 2, 32, 32, 32, 32, 32, 32 };

	lx_wpa_hmac_sha256(kck, 32, pieces, lengths, 7, confirm);
}

unsigned
lx_sae_build_confirm(struct lx_sae *sae, uint8_t *out, unsigned out_cap)
{
	if (sae == NULL || !sae->keys_derived || out == NULL || out_cap < LX_SAE_CONFIRM_BODY_LEN) {
		return (0);
	}
	if (sae->send_confirm < 0xffffu) {
		sae->send_confirm++;
	}
	out[0] = (uint8_t)(LX_SAE_AUTH_ALG & 0xffu);
	out[1] = (uint8_t)(LX_SAE_AUTH_ALG >> 8);
	out[2] = (uint8_t)(LX_SAE_SEQ_CONFIRM & 0xffu);
	out[3] = (uint8_t)(LX_SAE_SEQ_CONFIRM >> 8);
	out[4] = 0;
	out[5] = 0;
	out[6] = (uint8_t)(sae->send_confirm & 0xffu);
	out[7] = (uint8_t)(sae->send_confirm >> 8);
	sae_compute_confirm(sae->kck, sae->send_confirm,
	    sae->own_scalar, sae->own_elem_x, sae->own_elem_y,
	    sae->peer_scalar, sae->peer_elem_x, sae->peer_elem_y,
	    out + 8);
	return (LX_SAE_CONFIRM_BODY_LEN);
}

int
lx_sae_verify_confirm(const struct lx_sae *sae, const uint8_t *body, unsigned body_len)
{
	uint16_t alg, seq, status, peer_sc;
	uint8_t expected[32];
	uint32_t diff = 0;

	if (sae == NULL || !sae->keys_derived || body == NULL || body_len < LX_SAE_CONFIRM_BODY_LEN) {
		return (-1);
	}
	alg = (uint16_t)(body[0] | ((uint16_t)body[1] << 8));
	seq = (uint16_t)(body[2] | ((uint16_t)body[3] << 8));
	status = (uint16_t)(body[4] | ((uint16_t)body[5] << 8));
	if (alg != LX_SAE_AUTH_ALG || seq != LX_SAE_SEQ_CONFIRM || status != LX_SAE_STATUS_SUCCESS) {
		return (-1);
	}
	peer_sc = (uint16_t)(body[6] | ((uint16_t)body[7] << 8));
	sae_compute_confirm(sae->kck, peer_sc,
	    sae->peer_scalar, sae->peer_elem_x, sae->peer_elem_y,
	    sae->own_scalar, sae->own_elem_x, sae->own_elem_y,
	    expected);
	for (unsigned i = 0; i < 32; i++) {
		diff |= (uint32_t)(expected[i] ^ body[8 + i]);
	}
	memset(expected, 0, sizeof(expected));
	return (diff == 0 ? 0 : -1);
}

/* ---- Dynamic RSN IE parser & builder (AKM 2 PSK / AKM 6 PSK-SHA256 / AKM 8 SAE + 802.11w PMF) ------ */

static const uint8_t *
sae_find_ie(const uint8_t *elements, unsigned len, uint8_t eid)
{
	for (unsigned at = 0; at + 2 <= len && at + 2 + elements[at + 1] <= len; at += 2 + elements[at + 1]) {
		if (elements[at] == eid) {
			return (elements + at);
		}
	}
	return (NULL);
}

const char *
lx_rsn_select(const uint8_t *elements, unsigned elements_len, uint16_t capability,
    int security, struct lx_rsn_policy *policy)
{
	const uint8_t *rsn = sae_find_ie(elements, elements_len, 48);
	const uint8_t *rsnxe = sae_find_ie(elements, elements_len, 244);
	const uint8_t *at, *end;
	bool ccmp = false;
	unsigned count;

	memset(policy, 0, sizeof(*policy));
	if (security == 0) {		/* ANNIBALE_STA_OPEN */
		return (rsn != NULL || (capability & 0x10) != 0 ?
		    "it is protected, and was asked for as an open network" : NULL);
	}
	if (rsn == NULL) {
		return ((capability & 0x10) != 0 ? "it is protected by something older than WPA2" :
		    "it is not protected at all, and was asked for with a passphrase");
	}
	at = rsn + 2;
	end = at + rsn[1];
	if (end - at < 8 || at[0] != 1 || at[1] != 0 || at[2] != 0x00 || at[3] != 0x0f || at[4] != 0xac) {
		return ("its RSN element is not one this reads");
	}
	policy->group_cipher = at[5];
	count = (unsigned)at[6] | ((unsigned)at[7] << 8);
	at += 8;
	for (; count != 0 && end - at >= 4; count--, at += 4) {
		ccmp |= at[0] == 0x00 && at[1] == 0x0f && at[2] == 0xac && at[3] == 4;
	}
	if (count != 0 || end - at < 2) {
		return ("its RSN element names no kind of key management");
	}
	count = (unsigned)at[0] | ((unsigned)at[1] << 8);
	at += 2;
	for (; count != 0 && end - at >= 4; count--, at += 4) {
		if (at[0] == 0x00 && at[1] == 0x0f && at[2] == 0xac) {
			policy->has_psk |= at[3] == 2;
			policy->has_psk256 |= at[3] == 6;
			policy->has_sae |= at[3] == 8;
			policy->has_eap |= at[3] == 1 || at[3] == 5 || at[3] == 11 || at[3] == 12 || at[3] == 13;
		}
	}
	if (count != 0) {
		return ("its RSN element is truncated in key management");
	}
	if (end - at >= 2) {
		policy->mfpr = (at[0] & 0x40) != 0;
		policy->mfpc = (at[0] & 0x80) != 0;
	}
	if (policy->group_cipher != 4) {
		return ("it ciphers frames to everybody with something other than CCMP (TKIP, for old stations), which is not done here");
	}
	if (!ccmp) {
		return ("it does not offer CCMP");
	}
	/* Choose AKM: prefer SAE when requested (or pure-SAE AP), else PSK / PSK-SHA256. */
	if (security == 2 && policy->has_sae) {		/* ANNIBALE_STA_WPA3_SAE */
		policy->akm = 8;
		policy->use_pmf = true;
	} else if (policy->has_psk && !policy->mfpr && security != 2) {
		policy->akm = 2;
		policy->use_pmf = false;		/* preserve legacy WPA2-PSK non-PMF path */
	} else if (policy->has_psk256) {
		policy->akm = 6;
		policy->use_pmf = policy->mfpc || policy->mfpr;
	} else if (policy->has_psk) {
		policy->akm = 2;
		policy->use_pmf = policy->mfpr;
	} else if (policy->has_sae) {
		policy->akm = 8;
		policy->use_pmf = true;
	} else if (policy->has_eap) {
		return ("it is an 802.1X enterprise network (requires eapolclient pass-through)");
	} else {
		return ("it does not offer a supported passphrase key management suite");
	}
	policy->use_h2e = policy->akm == 8 && rsnxe != NULL && rsnxe[1] >= 1 && (rsnxe[2] & 0x20) != 0;
	return (NULL);
}

unsigned
lx_rsn_build(uint8_t *out, unsigned out_cap, const struct lx_rsn_policy *policy, const uint8_t *pmkid)
{
	uint8_t *at = out + 2;
	uint16_t caps = 0;

	if (policy == NULL || policy->group_cipher == 0 || policy->akm == 0 || out_cap < LX_SAE_RSN_MAX) return (0);
	*at++ = 1; *at++ = 0;							/* RSN Version 1 */
	*at++ = 0x00; *at++ = 0x0f; *at++ = 0xac; *at++ = policy->group_cipher;	/* Group Data Cipher */
	*at++ = 1; *at++ = 0; *at++ = 0x00; *at++ = 0x0f; *at++ = 0xac; *at++ = 0x04;	/* Pairwise CCMP */
	*at++ = 1; *at++ = 0; *at++ = 0x00; *at++ = 0x0f; *at++ = 0xac; *at++ = policy->akm;	/* AKM */
	if (policy->use_pmf) {
		caps |= 0x0080u;						/* MFPC */
		if (policy->mfpr || policy->akm == 8) caps |= 0x0040u;		/* MFPR */
	}
	*at++ = (uint8_t)(caps & 0xffu); *at++ = (uint8_t)(caps >> 8);
	if (policy->use_pmf || pmkid != NULL) {
		if (pmkid != NULL) {
			*at++ = 1; *at++ = 0;
			memcpy(at, pmkid, 16);
			at += 16;
		} else {
			*at++ = 0; *at++ = 0;
		}
		if (policy->use_pmf) {
			*at++ = 0x00; *at++ = 0x0f; *at++ = 0xac; *at++ = 0x06;	/* BIP-CMAC-128 */
		}
	}
	out[0] = 48;
	out[1] = (uint8_t)(at - (out + 2));
	if (policy->use_h2e && policy->akm == 8) {
		*at++ = 0xf4; *at++ = 0x01; *at++ = 0x20;			/* RSNXE: SAE H2E */
	}
	return ((unsigned)(at - out));
}

int
lx_sae_run_exchange(struct lx_sae *sae, const uint8_t own_mac[6], const uint8_t peer_mac[6],
    const uint8_t *ssid, unsigned ssid_len, const uint8_t *passphrase, unsigned passphrase_len,
    bool h2e, const uint8_t entropy[64], lx_sae_tx_wait_fn tx_wait, void *ctx)
{
	uint8_t body[LX_SAE_COMMIT_BODY_MAX], rx[LX_SAE_COMMIT_BODY_MAX];
	unsigned body_len, rx_len = 0;
	int ans = 0, rc = -1;

	if (tx_wait == NULL || lx_sae_init(sae, own_mac, peer_mac, ssid, ssid_len, passphrase, passphrase_len, h2e) != 0)
		return (-1);
	if ((body_len = lx_sae_build_commit(sae, entropy, body, sizeof(body))) == 0) return (-1);
	for (unsigned attempt = 0; attempt < 4; attempt++) {
		rx_len = 0;
		ans = tx_wait(ctx, body, body_len, rx, sizeof(rx), &rx_len);
		if (ans == 0) continue;
		if (ans != 1) return (-1);
		rc = lx_sae_process_commit(sae, rx, rx_len);
		if (rc == (int)LX_SAE_STATUS_ANTI_CLOGGING) {
			if ((body_len = lx_sae_format_commit(sae, body, sizeof(body))) == 0) return (-1);
			continue;
		}
		break;
	}
	if (rc != 0) return (ans == 0 ? 1 : -1);
	if ((body_len = lx_sae_build_confirm(sae, body, sizeof(body))) == 0) return (-1);
	ans = 0;
	for (unsigned attempt = 0; attempt < 3 && ans == 0; attempt++) {
		rx_len = 0;
		ans = tx_wait(ctx, body, body_len, rx, sizeof(rx), &rx_len);
	}
	return (ans == 2 && lx_sae_verify_confirm(sae, rx, rx_len) == 0 ? 0 : ans == 0 ? 1 : -1);
}
