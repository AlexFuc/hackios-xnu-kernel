/*
 * Clean-room baseline ISO/IEC 10918-1 JPEG encoder matching the 23G90
 * AppleJPEGDriver selector 3 / 4 ABI (sys/annibale_jpeg.h).
 *
 * Supports '420f' (full-range NV12), '420v' (video-range NV12), 'BGRA', and
 * 'L008' (grayscale) inputs, optional crop origin (crop_x, crop_y), Apple
 * quality presets 0..6, selector-4 natural-order custom quantization matrices,
 * and strict output bounds checking returning APPLEJPEG_IORET_NOSPACE.
 */
#ifndef _ANNIBALE_JPEG_CODEC_INC_
#define _ANNIBALE_JPEG_CODEC_INC_

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include "annibale_jpeg.h"

#define ANN_JPEG_FMT_420F  0x34323066u  /* '420f' */
#define ANN_JPEG_FMT_420V  0x34323076u  /* '420v' */
#define ANN_JPEG_FMT_BGRA  0x42475241u  /* 'BGRA' */
#define ANN_JPEG_FMT_L008  0x4c303038u  /* 'L008' */

struct annibale_jpeg_src {
	uint32_t       pixel_format;
	uint32_t       surface_w;
	uint32_t       surface_h;
	const uint8_t *plane0;
	size_t         plane0_stride;
	size_t         plane0_size;
	const uint8_t *plane1;
	size_t         plane1_stride;
	size_t         plane1_size;
};

/* Standard ITU-T T.81 Annex K zigzag order (zigzag index -> natural 8x8 index). */
static const uint8_t aj_zigzag[64] = {
	 0,  1,  8, 16,  9,  2,  3, 10,
	17, 24, 32, 25, 18, 11,  4,  5,
	12, 19, 26, 33, 40, 48, 41, 34,
	27, 20, 13,  6,  7, 14, 21, 28,
	35, 42, 49, 56, 57, 50, 43, 36,
	29, 22, 15, 23, 30, 37, 44, 51,
	58, 59, 52, 45, 38, 31, 39, 46,
	53, 60, 61, 54, 47, 55, 62, 63
};

/* ITU-T T.81 Annex K luminance & chrominance base tables (natural order). */
static const uint8_t aj_std_luma[64] = {
	16, 11, 10, 16, 24, 40, 51, 61,
	12, 12, 14, 19, 26, 58, 60, 55,
	14, 13, 16, 24, 40, 57, 69, 56,
	14, 17, 22, 29, 51, 87, 80, 62,
	18, 22, 37, 56, 68,109,103, 77,
	24, 35, 55, 64, 81,104,113, 92,
	49, 64, 78, 87,103,121,120,101,
	72, 92, 95, 98,112,100,103, 99
};

static const uint8_t aj_std_chroma[64] = {
	17, 18, 24, 47, 99, 99, 99, 99,
	18, 21, 26, 66, 99, 99, 99, 99,
	24, 26, 56, 99, 99, 99, 99, 99,
	47, 66, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99
};

/* ITU-T T.81 Annex K.3 standard Huffman tables (DC/AC, luma/chroma). */
static const uint8_t aj_dc_y_bits[16] = { 0,1,5,1,1,1,1,1,1,0,0,0,0,0,0,0 };
static const uint8_t aj_dc_y_vals[12] = { 0,1,2,3,4,5,6,7,8,9,10,11 };
static const uint8_t aj_dc_c_bits[16] = { 0,3,1,1,1,1,1,1,1,1,1,0,0,0,0,0 };
static const uint8_t aj_dc_c_vals[12] = { 0,1,2,3,4,5,6,7,8,9,10,11 };

static const uint8_t aj_ac_y_bits[16] = { 0,2,1,3,3,2,4,3,5,5,4,4,0,0,1,125 };
static const uint8_t aj_ac_y_vals[162] = {
	0x01,0x02,0x03,0x00,0x04,0x11,0x05,0x12,0x21,0x31,0x41,0x06,0x13,0x51,0x61,0x07,
	0x22,0x71,0x14,0x32,0x81,0x91,0xa1,0x08,0x23,0x42,0xb1,0xc1,0x15,0x52,0xd1,0xf0,
	0x24,0x33,0x62,0x72,0x82,0x09,0x0a,0x16,0x17,0x18,0x19,0x1a,0x25,0x26,0x27,0x28,
	0x29,0x2a,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,0x49,
	0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,0x69,
	0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x83,0x84,0x85,0x86,0x87,0x88,0x89,
	0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,
	0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,0xc4,0xc5,
	0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xe1,0xe2,
	0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
	0xf9,0xfa
};

static const uint8_t aj_ac_c_bits[16] = { 0,2,1,2,4,4,3,4,7,5,4,4,0,1,2,119 };
static const uint8_t aj_ac_c_vals[162] = {
	0x00,0x01,0x02,0x03,0x11,0x04,0x05,0x21,0x31,0x06,0x12,0x41,0x51,0x07,0x61,0x71,
	0x13,0x22,0x32,0x81,0x08,0x14,0x42,0x91,0xa1,0xb1,0xc1,0x09,0x23,0x33,0x52,0xf0,
	0x15,0x62,0x72,0xd1,0x0a,0x16,0x24,0x34,0xe1,0x25,0xf1,0x17,0x18,0x19,0x1a,0x26,
	0x27,0x28,0x29,0x2a,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,
	0x49,0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,
	0x69,0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x82,0x83,0x84,0x85,0x86,0x87,
	0x88,0x89,0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,
	0xa6,0xa7,0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,
	0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,
	0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
	0xf9,0xfa
};

/*
 * Exact Q13 orthonormal 8x8 DCT-II basis:
 *   c[u][x] = round(alpha(u) * cos((2x + 1) * u * pi / 16) * 8192)
 * where alpha(0) = 1/sqrt(8) and alpha(u>0) = 1/2.
 */
static const int16_t aj_dct[8][8] = {
	{  2896,  2896,  2896,  2896,  2896,  2896,  2896,  2896 },
	{  4017,  3406,  2276,   799,  -799, -2276, -3406, -4017 },
	{  3784,  1567, -1567, -3784, -3784, -1567,  1567,  3784 },
	{  3406,  -799, -4017, -2276,  2276,  4017,   799, -3406 },
	{  2896, -2896, -2896,  2896,  2896, -2896, -2896,  2896 },
	{  2276, -4017,   799,  3406, -3406,  -799,  4017, -2276 },
	{  1567, -3784,  3784, -1567, -1567,  3784, -3784,  1567 },
	{   799, -2276,  3406, -4017,  4017, -3406,  2276,  -799 }
};

struct aj_huff_lut {
	uint16_t code[256];
	uint8_t  len[256];
};

struct aj_bitwriter {
	uint8_t *dst;
	size_t   cap;
	size_t   pos;
	uint32_t bits;
	int      nbits;
	bool     overflow;
};

static inline void
aj_put_byte(struct aj_bitwriter *bw, uint8_t b)
{
	if (bw->pos >= bw->cap) {
		bw->overflow = true;
		return;
	}
	bw->dst[bw->pos++] = b;
}

static inline void
aj_put_be16(struct aj_bitwriter *bw, uint16_t v)
{
	aj_put_byte(bw, (uint8_t)(v >> 8));
	aj_put_byte(bw, (uint8_t)v);
}

static inline void
aj_put_bits(struct aj_bitwriter *bw, uint32_t val, int n)
{
	bw->bits = (bw->bits << n) | (val & ((1u << n) - 1u));
	bw->nbits += n;
	while (bw->nbits >= 8) {
		bw->nbits -= 8;
		uint8_t byte = (uint8_t)(bw->bits >> bw->nbits);
		aj_put_byte(bw, byte);
		if (byte == 0xffu) aj_put_byte(bw, 0x00u);
	}
}

static inline void
aj_flush_bits(struct aj_bitwriter *bw)
{
	if (bw->nbits > 0) {
		aj_put_bits(bw, 0x7fu, 8 - bw->nbits);
	}
}

static void
aj_build_huff(struct aj_huff_lut *lut, const uint8_t bits[16], const uint8_t *vals)
{
	memset(lut, 0, sizeof(*lut));
	uint32_t code = 0u;
	size_t idx = 0u;
	for (int len = 1; len <= 16; len++) {
		for (int i = 0; i < bits[len - 1]; i++) {
			uint8_t sym = vals[idx++];
			lut->code[sym] = (uint16_t)code;
			lut->len[sym] = (uint8_t)len;
			code++;
		}
		code <<= 1;
	}
}

static inline int
aj_bit_size(int v)
{
	unsigned a = (unsigned)(v < 0 ? -v : v);
	int n = 0;
	while (a != 0u) { a >>= 1; n++; }
	return n;
}

static void
aj_encode_block(struct aj_bitwriter *bw, const int16_t block[64], const uint8_t qnat[64],
    const struct aj_huff_lut *dc_lut, const struct aj_huff_lut *ac_lut, int *prev_dc)
{
	int32_t tmp[64];
	int16_t coef[64];
	/* Row pass: keep 2 fractional bits (>> 11). */
	for (int r = 0; r < 8; r++) {
		const int16_t *in = block + r * 8;
		for (int u = 0; u < 8; u++) {
			int32_t s = 0;
			for (int x = 0; x < 8; x++) s += (int32_t)in[x] * aj_dct[u][x];
			tmp[r * 8 + u] = (s >= 0 ? (s + 1024) : (s - 1024)) / 2048;
		}
	}
	/* Column pass (>> 15) + symmetric quantization. */
	for (int u = 0; u < 8; u++) {
		for (int v = 0; v < 8; v++) {
			int32_t s = 0;
			for (int y = 0; y < 8; y++) s += tmp[y * 8 + u] * aj_dct[v][y];
			int32_t c = (s >= 0 ? (s + 16384) : (s - 16384)) / 32768;
			int32_t q = qnat[v * 8 + u];
			int32_t half = q / 2;
			coef[v * 8 + u] = (int16_t)((c >= 0 ? (c + half) : (c - half)) / q);
		}
	}

	/* DC differential coding. */
	int dc = coef[0];
	int diff = dc - *prev_dc;
	*prev_dc = dc;
	int s = aj_bit_size(diff);
	aj_put_bits(bw, dc_lut->code[s], dc_lut->len[s]);
	if (s > 0) {
		uint32_t enc = (uint32_t)(diff < 0 ? diff + ((1 << s) - 1) : diff);
		aj_put_bits(bw, enc, s);
	}

	/* AC run-length Huffman coding in zigzag order. */
	int run = 0;
	for (int k = 1; k < 64; k++) {
		int ac = coef[aj_zigzag[k]];
		if (ac == 0) {
			run++;
			continue;
		}
		while (run >= 16) {
			aj_put_bits(bw, ac_lut->code[0xf0], ac_lut->len[0xf0]);
			run -= 16;
		}
		int sz = aj_bit_size(ac);
		uint8_t rs = (uint8_t)((run << 4) | sz);
		aj_put_bits(bw, ac_lut->code[rs], ac_lut->len[rs]);
		uint32_t enc = (uint32_t)(ac < 0 ? ac + ((1 << sz) - 1) : ac);
		aj_put_bits(bw, enc, sz);
		run = 0;
	}
	if (run > 0) {
		aj_put_bits(bw, ac_lut->code[0x00], ac_lut->len[0x00]);
	}
}

static void
aj_scale_qtable(uint8_t out[64], const uint8_t base[64], uint32_t apple_q)
{
	/* Map Apple 0..6 hardware presets to IJG 50..96 quality levels. */
	static const uint32_t ijg_map[7] = { 50u, 65u, 75u, 82u, 88u, 92u, 96u };
	uint32_t q = ijg_map[apple_q > 6u ? 6u : apple_q];
	uint32_t scale = q < 50u ? (5000u / q) : (200u - 2u * q);
	for (int i = 0; i < 64; i++) {
		uint32_t v = ((uint32_t)base[i] * scale + 50u) / 100u;
		if (v < 1u) v = 1u;
		if (v > 255u) v = 255u;
		out[i] = (uint8_t)v;
	}
}

static inline uint8_t
aj_clamp_u8(int v)
{
	return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

/* Video-range (16..235 / 16..240) to full-range JFIF (0..255) conversion. */
static inline int16_t
aj_y_to_level(uint8_t y, bool video_range)
{
	if (!video_range) return (int16_t)y - 128;
	int v = ((int)y - 16) * 298 + 128;
	return (int16_t)aj_clamp_u8(v >> 8) - 128;
}

static inline int16_t
aj_c_to_level(uint8_t c, bool video_range)
{
	if (!video_range) return (int16_t)c - 128;
	int v = (((int)c - 128) * 292 + (128 << 8) + 128) >> 8;
	return (int16_t)aj_clamp_u8(v) - 128;
}

static void
aj_write_dht(struct aj_bitwriter *bw, uint8_t tc_th, const uint8_t bits[16],
    const uint8_t *vals, size_t nvals)
{
	aj_put_be16(bw, 0xffc4u);
	aj_put_be16(bw, (uint16_t)(2u + 1u + 16u + nvals));
	aj_put_byte(bw, tc_th);
	for (int i = 0; i < 16; i++) aj_put_byte(bw, bits[i]);
	for (size_t i = 0; i < nvals; i++) aj_put_byte(bw, vals[i]);
}

static void
aj_write_dqt(struct aj_bitwriter *bw, uint8_t id, const uint8_t qnat[64])
{
	aj_put_be16(bw, 0xffdbu);
	aj_put_be16(bw, 67u);
	aj_put_byte(bw, id);
	for (int k = 0; k < 64; k++) aj_put_byte(bw, qnat[aj_zigzag[k]]);
}

static bool
aj_validate_src(const struct annibale_jpeg_src *s, const struct applejpeg_params *p)
{
	if (s == NULL || s->plane0 == NULL || s->surface_w == 0u || s->surface_h == 0u) return false;
	if ((uint64_t)p->crop_x + p->width > s->surface_w ||
	    (uint64_t)p->crop_y + p->height > s->surface_h) return false;
	uint32_t fmt = s->pixel_format;
	if (fmt == ANN_JPEG_FMT_420F || fmt == ANN_JPEG_FMT_420V) {
		if (s->plane1 == NULL || s->plane0_stride < s->surface_w) return false;
		size_t uv_h = (s->surface_h + 1u) / 2u;
		size_t uv_w = ((s->surface_w + 1u) / 2u) * 2u;
		if (s->plane1_stride < uv_w) return false;
		if ((uint64_t)(s->surface_h - 1u) * s->plane0_stride + s->surface_w > s->plane0_size) return false;
		if ((uint64_t)(uv_h - 1u) * s->plane1_stride + uv_w > s->plane1_size) return false;
		return true;
	}
	if (fmt == ANN_JPEG_FMT_BGRA) {
		if (s->plane0_stride < (size_t)s->surface_w * 4u) return false;
		return (uint64_t)(s->surface_h - 1u) * s->plane0_stride + (size_t)s->surface_w * 4u <= s->plane0_size;
	}
	if (fmt == ANN_JPEG_FMT_L008) {
		if (s->plane0_stride < s->surface_w) return false;
		return (uint64_t)(s->surface_h - 1u) * s->plane0_stride + s->surface_w <= s->plane0_size;
	}
	return false;
}

static uint32_t
annibale_jpeg_encode_baseline(uint32_t selector, const struct applejpeg_encode_ext *ext, size_t in_size,
    const struct annibale_jpeg_src *src, uint8_t *dst, size_t dst_cap, uint32_t *out_bytes)
{
	if (out_bytes != NULL) *out_bytes = 0u;
	uint32_t vr = applejpeg_validate_encode_req(selector, ext, in_size);
	if (vr != APPLEJPEG_IORET_SUCCESS) return vr;
	if (dst == NULL || dst_cap == 0u || !aj_validate_src(src, &ext->base)) return APPLEJPEG_IORET_BAD_ARG;

	const struct applejpeg_params *p = &ext->base;
	bool gray = (src->pixel_format == ANN_JPEG_FMT_L008) || (p->subsampling == APPLEJPEG_SUBSAMPLING_400);
	bool video_range = (src->pixel_format == ANN_JPEG_FMT_420V);
	bool is_nv12 = (src->pixel_format == ANN_JPEG_FMT_420F || video_range);
	bool is_bgra = (src->pixel_format == ANN_JPEG_FMT_BGRA);

	uint8_t qy[64], qc[64];
	if (selector == APPLEJPEG_SEL_ENCODE_EXT && (p->flags & APPLEJPEG_FLAG_CUSTOM_QTABLES) != 0u) {
		memcpy(qy, ext->luma_qtable, 64u);
		memcpy(qc, ext->chroma_qtable, 64u);
	} else if (selector == APPLEJPEG_SEL_ENCODE_V2 && (p->flags & APPLEJPEG_FLAG_CUSTOM_QTABLES) != 0u) {
		const struct applejpeg_encode_v2 *v2 = (const struct applejpeg_encode_v2 *)(const void *)ext;
		for (size_t i = 0u; i < 64u; i++) {
			qy[i] = (uint8_t)v2->luma_qtable16[i];
			qc[i] = (uint8_t)v2->chroma_qtable16[i];
		}
	} else {
		uint32_t q = applejpeg_unpack_quality(p->quality);
		aj_scale_qtable(qy, aj_std_luma, q);
		aj_scale_qtable(qc, aj_std_chroma, q);
	}

	struct aj_huff_lut dc_y, ac_y, dc_c, ac_c;
	aj_build_huff(&dc_y, aj_dc_y_bits, aj_dc_y_vals);
	aj_build_huff(&ac_y, aj_ac_y_bits, aj_ac_y_vals);
	if (!gray) {
		aj_build_huff(&dc_c, aj_dc_c_bits, aj_dc_c_vals);
		aj_build_huff(&ac_c, aj_ac_c_bits, aj_ac_c_vals);
	}

	struct aj_bitwriter bw = { .dst = dst, .cap = dst_cap };
	/* SOI + JFIF APP0 */
	aj_put_be16(&bw, 0xffd8u);
	aj_put_be16(&bw, 0xffe0u);
	aj_put_be16(&bw, 16u);
	static const uint8_t jfif[14] = { 'J','F','I','F',0, 1,1, 0, 0,1, 0,1, 0,0 };
	for (int i = 0; i < 14; i++) aj_put_byte(&bw, jfif[i]);

	/* DQT */
	aj_write_dqt(&bw, 0u, qy);
	if (!gray) aj_write_dqt(&bw, 1u, qc);

	/* SOF0 (baseline DCT) */
	uint8_t ncomp = gray ? 1u : 3u;
	aj_put_be16(&bw, 0xffc0u);
	aj_put_be16(&bw, (uint16_t)(8u + 3u * ncomp));
	aj_put_byte(&bw, 8u);
	aj_put_be16(&bw, (uint16_t)p->height);
	aj_put_be16(&bw, (uint16_t)p->width);
	aj_put_byte(&bw, ncomp);
	if (gray) {
		aj_put_byte(&bw, 1u); aj_put_byte(&bw, 0x11u); aj_put_byte(&bw, 0u);
	} else {
		aj_put_byte(&bw, 1u); aj_put_byte(&bw, 0x22u); aj_put_byte(&bw, 0u);
		aj_put_byte(&bw, 2u); aj_put_byte(&bw, 0x11u); aj_put_byte(&bw, 1u);
		aj_put_byte(&bw, 3u); aj_put_byte(&bw, 0x11u); aj_put_byte(&bw, 1u);
	}

	/* DHT */
	aj_write_dht(&bw, 0x00u, aj_dc_y_bits, aj_dc_y_vals, sizeof(aj_dc_y_vals));
	aj_write_dht(&bw, 0x10u, aj_ac_y_bits, aj_ac_y_vals, sizeof(aj_ac_y_vals));
	if (!gray) {
		aj_write_dht(&bw, 0x01u, aj_dc_c_bits, aj_dc_c_vals, sizeof(aj_dc_c_vals));
		aj_write_dht(&bw, 0x11u, aj_ac_c_bits, aj_ac_c_vals, sizeof(aj_ac_c_vals));
	}

	/* SOS */
	aj_put_be16(&bw, 0xffdau);
	aj_put_be16(&bw, (uint16_t)(6u + 2u * ncomp));
	aj_put_byte(&bw, ncomp);
	aj_put_byte(&bw, 1u); aj_put_byte(&bw, 0x00u);
	if (!gray) {
		aj_put_byte(&bw, 2u); aj_put_byte(&bw, 0x11u);
		aj_put_byte(&bw, 3u); aj_put_byte(&bw, 0x11u);
	}
	aj_put_byte(&bw, 0u); aj_put_byte(&bw, 63u); aj_put_byte(&bw, 0u);

	int prev_y = 0, prev_cb = 0, prev_cr = 0;
	uint32_t mcu_step = gray ? 8u : 16u;
	uint32_t max_x = p->width - 1u, max_y = p->height - 1u;

	for (uint32_t my = 0; my < p->height && !bw.overflow; my += mcu_step) {
		for (uint32_t mx = 0; mx < p->width && !bw.overflow; mx += mcu_step) {
			if (gray) {
				int16_t yb[64];
				for (uint32_t r = 0; r < 8u; r++) {
					uint32_t sy = p->crop_y + (my + r < p->height ? my + r : max_y);
					const uint8_t *row = src->plane0 + (size_t)sy * src->plane0_stride;
					for (uint32_t c = 0; c < 8u; c++) {
						uint32_t sx = p->crop_x + (mx + c < p->width ? mx + c : max_x);
						if (is_bgra) {
							const uint8_t *px = row + (size_t)sx * 4u;
							int yv = (77 * px[2] + 150 * px[1] + 29 * px[0] + 128) >> 8;
							yb[r * 8u + c] = (int16_t)yv - 128;
						} else {
							yb[r * 8u + c] = aj_y_to_level(row[sx], video_range);
						}
					}
				}
				aj_encode_block(&bw, yb, qy, &dc_y, &ac_y, &prev_y);
				continue;
			}
			int16_t y16[16][16], cb8[64], cr8[64];
			if (is_nv12) {
				for (uint32_t r = 0; r < 16u; r++) {
					uint32_t sy = p->crop_y + (my + r < p->height ? my + r : max_y);
					const uint8_t *yrow = src->plane0 + (size_t)sy * src->plane0_stride;
					for (uint32_t c = 0; c < 16u; c++) {
						uint32_t sx = p->crop_x + (mx + c < p->width ? mx + c : max_x);
						y16[r][c] = aj_y_to_level(yrow[sx], video_range);
					}
				}
				uint32_t uv_max_x = (src->surface_w + 1u) / 2u - 1u;
				uint32_t uv_max_y = (src->surface_h + 1u) / 2u - 1u;
				for (uint32_t r = 0; r < 8u; r++) {
					uint32_t sy = (p->crop_y + (my + r * 2u < p->height ? my + r * 2u : max_y)) / 2u;
					if (sy > uv_max_y) sy = uv_max_y;
					const uint8_t *uvrow = src->plane1 + (size_t)sy * src->plane1_stride;
					for (uint32_t c = 0; c < 8u; c++) {
						uint32_t sx = (p->crop_x + (mx + c * 2u < p->width ? mx + c * 2u : max_x)) / 2u;
						if (sx > uv_max_x) sx = uv_max_x;
						cb8[r * 8u + c] = aj_c_to_level(uvrow[sx * 2u], video_range);
						cr8[r * 8u + c] = aj_c_to_level(uvrow[sx * 2u + 1u], video_range);
					}
				}
			} else {
				/* BGRA -> JFIF BT.601 full-range YCbCr 4:2:0 */
				int32_t cb_acc[64] = {0}, cr_acc[64] = {0};
				for (uint32_t r = 0; r < 16u; r++) {
					uint32_t sy = p->crop_y + (my + r < p->height ? my + r : max_y);
					const uint8_t *row = src->plane0 + (size_t)sy * src->plane0_stride;
					for (uint32_t c = 0; c < 16u; c++) {
						uint32_t sx = p->crop_x + (mx + c < p->width ? mx + c : max_x);
						const uint8_t *px = row + (size_t)sx * 4u;
						int b = px[0], g = px[1], red = px[2];
						int yv = (19595 * red + 38470 * g + 7471 * b + 32768) >> 16;
						int cbv = ((-11056 * red - 21712 * g + 32768 * b + 32768) >> 16) + 128;
						int crv = ((32768 * red - 27440 * g - 5328 * b + 32768) >> 16) + 128;
						y16[r][c] = (int16_t)aj_clamp_u8(yv) - 128;
						size_t ci = (r / 2u) * 8u + (c / 2u);
						cb_acc[ci] += aj_clamp_u8(cbv);
						cr_acc[ci] += aj_clamp_u8(crv);
					}
				}
				for (int i = 0; i < 64; i++) {
					cb8[i] = (int16_t)((cb_acc[i] + 2) >> 2) - 128;
					cr8[i] = (int16_t)((cr_acc[i] + 2) >> 2) - 128;
				}
			}
			for (uint32_t by = 0; by < 2u; by++) {
				for (uint32_t bx = 0; bx < 2u; bx++) {
					int16_t yb[64];
					for (uint32_t r = 0; r < 8u; r++) {
						memcpy(yb + r * 8u, &y16[by * 8u + r][bx * 8u], 8u * sizeof(int16_t));
					}
					aj_encode_block(&bw, yb, qy, &dc_y, &ac_y, &prev_y);
				}
			}
			aj_encode_block(&bw, cb8, qc, &dc_c, &ac_c, &prev_cb);
			aj_encode_block(&bw, cr8, qc, &dc_c, &ac_c, &prev_cr);
		}
	}
	aj_flush_bits(&bw);
	aj_put_be16(&bw, 0xffd9u); /* EOI */
	if (bw.overflow || bw.pos > UINT32_MAX) return APPLEJPEG_IORET_NOSPACE;
	if (out_bytes != NULL) *out_bytes = (uint32_t)bw.pos;
	return APPLEJPEG_IORET_SUCCESS;
}

#endif /* _ANNIBALE_JPEG_CODEC_INC_ */
