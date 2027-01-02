/*
 * waffle_face_embed.h - Pure-C landmark-aligned local face embedding
 * (illumination-normalized multi-block HoG + spatial intensity/chroma +
 * normalized facial landmark geometry) for OnePlus 12 (waffle, SM8650).
 *
 * Used automatically when Apple Vision's VNGenerateImageFeaturePrintRequest
 * cannot load its Espresso sceneprint network on stock iOS 26 (23G90 ships
 * only H18 ANE .hwx weights for sceneprint, returning espresso error -2 on
 * non-ANE SoCs).  Runs in ~0.2 ms on CPU with zero GPU/ANE dependencies.
 *
 * Pure C11/C++17 with no Objective-C or kernel-only headers so host tests
 * compile and exercise it directly under ASan/UBSan.
 */
#ifndef WAFFLE_FACE_EMBED_H
#define WAFFLE_FACE_EMBED_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WFFACE_EMBED_MAGIC          "WFEMB01\0"
#define WFFACE_EMBED_VERSION        1u
#define WFFACE_EMBED_DIM            576u
#define WFFACE_EMBED_BLOB_HEADER    16u
#define WFFACE_EMBED_BLOB_SIZE      (WFFACE_EMBED_BLOB_HEADER + WFFACE_EMBED_DIM * 4u + 4u)
/* Calibrated on assets/fixtures/faceid across poses, EXIF rotations & 0.45x dark:
 * same-person 0.079..0.340 vs impostor 0.718..0.806. */
#define WFFACE_EMBED_THRESHOLD      0.440f

enum {
	WFFACE_LM_LEFT_EYE     = (1u << 0),
	WFFACE_LM_RIGHT_EYE    = (1u << 1),
	WFFACE_LM_NOSE         = (1u << 2),
	WFFACE_LM_NOSE_CREST   = (1u << 3),
	WFFACE_LM_OUTER_LIPS   = (1u << 4),
	WFFACE_LM_INNER_LIPS   = (1u << 5),
	WFFACE_LM_LEFT_BROW    = (1u << 6),
	WFFACE_LM_RIGHT_BROW   = (1u << 7),
	WFFACE_LM_CONTOUR      = (1u << 8),
};

/* Normalized top-down [0,1]x[0,1] oriented coordinates of facial landmark centers. */
struct wfface_landmarks_norm {
	uint32_t mask;
	float left_eye[2];
	float right_eye[2];
	float nose[2];
	float nose_crest[2];
	float outer_lips[2];
	float inner_lips[2];
	float left_brow[2];
	float right_brow[2];
	float contour[2];
};

static inline uint32_t
wfemb_crc32(const uint8_t *data, size_t len)
{
	uint32_t crc = 0xffffffffu;
	for (size_t i = 0; i < len; i++) {
		crc ^= data[i];
		for (int k = 0; k < 8; k++) {
			crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
		}
	}
	return ~crc;
}

static inline void
wfemb_put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline uint32_t
wfemb_get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	    ((uint32_t)p[3] << 24);
}

/* Bilinear sample of BGRA buffer (top-left origin, w x h) at oriented top-down
 * normalized coordinate (u, v) in [0,1]x[0,1] for EXIF orient 1/3/6/8. */
static inline void
wfemb_sample_oriented_bgra(const uint8_t *base, size_t bpr, uint32_t w, uint32_t h,
    uint32_t exif_orient, float u, float v, float *rOut, float *gOut, float *bOut)
{
	float sx, sy;
	switch (exif_orient) {
	case 3u: /* Down (180) */
		sx = (1.0f - u) * (float)(w - 1u);
		sy = (1.0f - v) * (float)(h - 1u);
		break;
	case 6u: /* Right (90 CW to upright) */
		sx = v * (float)(w - 1u);
		sy = (1.0f - u) * (float)(h - 1u);
		break;
	case 8u: /* Left (90 CCW to upright) */
		sx = (1.0f - v) * (float)(w - 1u);
		sy = u * (float)(h - 1u);
		break;
	case 1u: /* Up */
	default:
		sx = u * (float)(w - 1u);
		sy = v * (float)(h - 1u);
		break;
	}
	if (sx < 0.0f) sx = 0.0f;
	if (sx > (float)(w - 1u)) sx = (float)(w - 1u);
	if (sy < 0.0f) sy = 0.0f;
	if (sy > (float)(h - 1u)) sy = (float)(h - 1u);

	uint32_t x0 = (uint32_t)sx;
	uint32_t y0 = (uint32_t)sy;
	uint32_t x1 = (x0 + 1u < w) ? (x0 + 1u) : x0;
	uint32_t y1 = (y0 + 1u < h) ? (y0 + 1u) : y0;
	float fx = sx - (float)x0;
	float fy = sy - (float)y0;

	const uint8_t *p00 = base + (size_t)y0 * bpr + (size_t)x0 * 4u;
	const uint8_t *p10 = base + (size_t)y0 * bpr + (size_t)x1 * 4u;
	const uint8_t *p01 = base + (size_t)y1 * bpr + (size_t)x0 * 4u;
	const uint8_t *p11 = base + (size_t)y1 * bpr + (size_t)x1 * 4u;
	float w00 = (1.0f - fx) * (1.0f - fy);
	float w10 = fx * (1.0f - fy);
	float w01 = (1.0f - fx) * fy;
	float w11 = fx * fy;

	*bOut = (w00 * p00[0] + w10 * p10[0] + w01 * p01[0] + w11 * p11[0]) * (1.0f / 255.0f);
	*gOut = (w00 * p00[1] + w10 * p10[1] + w01 * p01[1] + w11 * p11[1]) * (1.0f / 255.0f);
	*rOut = (w00 * p00[2] + w10 * p10[2] + w01 * p01[2] + w11 * p11[2]) * (1.0f / 255.0f);
}

/* Compute a 576-dim L2-normalized local face embedding from a BGRA buffer.
 * (bx, by, bw, bh) is Vision's normalized bottom-left bbox in oriented space. */
static inline bool
wfface_embed_from_bgra(const uint8_t *base, size_t bpr, uint32_t w, uint32_t h,
    uint32_t exif_orient, float bx, float by, float bw, float bh,
    const struct wfface_landmarks_norm *lm, float out[WFFACE_EMBED_DIM])
{
	if (base == NULL || out == NULL || w < 16u || h < 16u ||
	    bpr < (size_t)w * 4u || bw <= 0.02f || bh <= 0.02f) {
		return false;
	}

	float ow = (exif_orient == 6u || exif_orient == 8u) ? (float)h : (float)w;
	float oh = (exif_orient == 6u || exif_orient == 8u) ? (float)w : (float)h;
	float cxPx = (bx + bw * 0.5f) * ow;
	float cyPx = (1.0f - (by + bh * 0.5f)) * oh;
	float scalePx = 0.5f * (bw * ow + bh * oh) * 1.08f;
	float angle = 0.0f;
	float geom[16];
	memset(geom, 0, sizeof(geom));
	bool haveLm = false;

	if (lm != NULL &&
	    (lm->mask & (WFFACE_LM_LEFT_EYE | WFFACE_LM_RIGHT_EYE)) ==
	    (WFFACE_LM_LEFT_EYE | WFFACE_LM_RIGHT_EYE)) {
		float lx = lm->left_eye[0] * ow, ly = lm->left_eye[1] * oh;
		float rx = lm->right_eye[0] * ow, ry = lm->right_eye[1] * oh;
		float dx = rx - lx, dy = ry - ly;
		float eyeDist = sqrtf(dx * dx + dy * dy);
		if (eyeDist > 4.0f) {
			haveLm = true;
			angle = atan2f(dy, dx);
			float emx = 0.5f * (lx + rx);
			float emy = 0.5f * (ly + ry);
			scalePx = eyeDist / 0.39f;
			float ux = cosf(angle), uy = sinf(angle);
			float vx = -uy, vy = ux;
			cxPx = emx + vx * (0.16f * scalePx);
			cyPx = emy + vy * (0.16f * scalePx);

			const uint32_t flags[7] = {
				WFFACE_LM_NOSE, WFFACE_LM_NOSE_CREST, WFFACE_LM_OUTER_LIPS,
				WFFACE_LM_INNER_LIPS, WFFACE_LM_LEFT_BROW, WFFACE_LM_RIGHT_BROW,
				WFFACE_LM_CONTOUR,
			};
			const float *pts[7] = {
				lm->nose, lm->nose_crest, lm->outer_lips,
				lm->inner_lips, lm->left_brow, lm->right_brow, lm->contour,
			};
			for (int k = 0; k < 7; k++) {
				if ((lm->mask & flags[k]) != 0u) {
					float px = pts[k][0] * ow - emx;
					float py = pts[k][1] * oh - emy;
					geom[k * 2] = (px * ux + py * uy) / eyeDist;
					geom[k * 2 + 1] = (px * vx + py * vy) / eyeDist;
				}
			}
		}
	}
	if (scalePx < 8.0f) {
		return false;
	}

	float cA = cosf(angle), sA = sinf(angle);
	float gray[64][64], crCh[64][64], cbCh[64][64];
	for (int py = 0; py < 64; py++) {
		float ny = ((float)py + 0.5f) * (1.0f / 64.0f) - 0.5f;
		for (int px = 0; px < 64; px++) {
			float nx = ((float)px + 0.5f) * (1.0f / 64.0f) - 0.5f;
			float ox = cxPx + (nx * cA - ny * sA) * scalePx;
			float oy = cyPx + (nx * sA + ny * cA) * scalePx;
			float r, g, b;
			wfemb_sample_oriented_bgra(base, bpr, w, h, exif_orient,
			    ox / ow, oy / oh, &r, &g, &b);
			float lum = 0.299f * r + 0.587f * g + 0.114f * b;
			gray[py][px] = sqrtf(lum > 0.0f ? lum : 0.0f);
			float s = r + g + b + 0.05f;
			crCh[py][px] = (r - g) / s;
			cbCh[py][px] = (b - 0.5f * (r + g)) / s;
		}
	}

	/* Illumination normalization: radius-4 DoG high-pass + RMS tanh compression. */
	float dog[64][64], norm[64][64];
	float energy = 0.0f;
	for (int y = 0; y < 64; y++) {
		for (int x = 0; x < 64; x++) {
			float sum = 0.0f;
			for (int dy = -4; dy <= 4; dy++) {
				int yy = y + dy;
				if (yy < 0) yy = 0; else if (yy > 63) yy = 63;
				for (int dx = -4; dx <= 4; dx++) {
					int xx = x + dx;
					if (xx < 0) xx = 0; else if (xx > 63) xx = 63;
					sum += gray[yy][xx];
				}
			}
			float d = gray[y][x] - sum * (1.0f / 81.0f);
			dog[y][x] = d;
			energy += d * d;
		}
	}
	float invRms = 1.0f / sqrtf(energy * (1.0f / 4096.0f) + 1e-5f);
	for (int y = 0; y < 64; y++) {
		for (int x = 0; x < 64; x++) {
			norm[y][x] = tanhf(dog[y][x] * invRms * 0.5f);
		}
	}

	memset(out, 0, sizeof(float) * WFFACE_EMBED_DIM);

	/* 1. Elliptically-masked signed HoG: 8x8 cells x 8 bins = 512 dims. */
	float hog[8][8][8];
	memset(hog, 0, sizeof(hog));
	const float twoPi = 6.28318530718f;
	for (int y = 1; y < 63; y++) {
		float ny = ((float)y - 31.5f) * (1.0f / 31.5f);
		for (int x = 1; x < 63; x++) {
			float nx = ((float)x - 31.5f) * (1.0f / 31.5f);
			float r2 = nx * nx * 1.25f + ny * ny * 0.95f;
			if (r2 > 1.05f) continue;
			float wEll = (r2 < 0.65f) ? 1.0f : ((1.05f - r2) * 2.5f);
			float gx = norm[y][x + 1] - norm[y][x - 1];
			float gy = norm[y + 1][x] - norm[y - 1][x];
			float mag = sqrtf(gx * gx + gy * gy) * wEll;
			float ang = atan2f(gy, gx);
			if (ang < 0.0f) ang += twoPi;
			float binF = ang * (8.0f / twoPi);
			int b0 = ((int)binF) & 7;
			int b1 = (b0 + 1) & 7;
			float f = binF - floorf(binF);
			hog[y >> 3][x >> 3][b0] += mag * (1.0f - f);
			hog[y >> 3][x >> 3][b1] += mag * f;
		}
	}
	for (int cy_i = 0; cy_i < 8; cy_i++) {
		for (int cx_i = 0; cx_i < 8; cx_i++) {
			float s = 1e-6f;
			for (int b = 0; b < 8; b++) s += hog[cy_i][cx_i][b] * hog[cy_i][cx_i][b];
			float inv = 1.0f / sqrtf(s);
			float *dst = out + (cy_i * 8 + cx_i) * 8;
			float s2 = 1e-6f;
			for (int b = 0; b < 8; b++) {
				float v = hog[cy_i][cx_i][b] * inv;
				if (v > 0.45f) v = 0.45f;
				dst[b] = v;
				s2 += v * v;
			}
			float inv2 = 1.0f / sqrtf(s2);
			for (int b = 0; b < 8; b++) dst[b] *= inv2;
		}
	}

	/* 2. Spatial 4x4 intensity + normalized chroma (48 dims) + landmark geometry (16 dims). */
	float patch[48];
	memset(patch, 0, sizeof(patch));
	for (int cy_i = 0; cy_i < 4; cy_i++) {
		for (int cx_i = 0; cx_i < 4; cx_i++) {
			float sy = 0.0f, sr = 0.0f, sb = 0.0f;
			for (int dy = 0; dy < 16; dy++) {
				for (int dx = 0; dx < 16; dx++) {
					int y = cy_i * 16 + dy;
					int x = cx_i * 16 + dx;
					sy += norm[y][x];
					sr += crCh[y][x];
					sb += cbCh[y][x];
				}
			}
			int k = cy_i * 4 + cx_i;
			patch[k] = sy * (1.0f / 256.0f);
			patch[16 + k] = sr * (1.0f / 256.0f);
			patch[32 + k] = sb * (1.0f / 256.0f);
		}
	}
	for (int g = 0; g < 3; g++) {
		float m = 0.0f, s = 1e-6f;
		for (int i = 0; i < 16; i++) m += patch[g * 16 + i];
		m *= (1.0f / 16.0f);
		for (int i = 0; i < 16; i++) {
			patch[g * 16 + i] -= m;
			s += patch[g * 16 + i] * patch[g * 16 + i];
		}
		float inv = (g == 0 ? 2.5f : 1.5f) / sqrtf(s);
		for (int i = 0; i < 16; i++) out[512 + g * 16 + i] = patch[g * 16 + i] * inv;
	}
	if (haveLm) {
		float s = 1e-6f;
		for (int i = 0; i < 14; i++) s += geom[i] * geom[i];
		float inv = 2.0f / sqrtf(s);
		for (int i = 0; i < 14; i++) out[560 + i] = geom[i] * inv;
	}

	float tot = 1e-8f;
	for (uint32_t i = 0; i < WFFACE_EMBED_DIM; i++) tot += out[i] * out[i];
	float invT = 1.0f / sqrtf(tot);
	for (uint32_t i = 0; i < WFFACE_EMBED_DIM; i++) out[i] *= invT;
	return true;
}

static inline float
wfface_embed_distance(const float a[WFFACE_EMBED_DIM], const float b[WFFACE_EMBED_DIM])
{
	if (a == NULL || b == NULL) {
		return 2.0f;
	}
	double sum2 = 0.0;
	for (uint32_t i = 0; i < WFFACE_EMBED_DIM; i++) {
		double d = (double)a[i] - (double)b[i];
		sum2 += d * d;
	}
	return (float)sqrt(sum2);
}

static inline void
wfface_embed_blob_encode(const float vec[WFFACE_EMBED_DIM], uint8_t out[WFFACE_EMBED_BLOB_SIZE])
{
	memset(out, 0, WFFACE_EMBED_BLOB_SIZE);
	memcpy(out, WFFACE_EMBED_MAGIC, 8);
	wfemb_put_le32(out + 8, WFFACE_EMBED_VERSION);
	wfemb_put_le32(out + 12, WFFACE_EMBED_DIM);
	memcpy(out + WFFACE_EMBED_BLOB_HEADER, vec, WFFACE_EMBED_DIM * sizeof(float));
	uint32_t crc = wfemb_crc32(out, WFFACE_EMBED_BLOB_SIZE - 4u);
	wfemb_put_le32(out + WFFACE_EMBED_BLOB_SIZE - 4u, crc);
}

static inline bool
wfface_embed_blob_decode(const uint8_t *buf, size_t len, float out[WFFACE_EMBED_DIM])
{
	if (buf == NULL || out == NULL || len != WFFACE_EMBED_BLOB_SIZE) {
		return false;
	}
	if (memcmp(buf, WFFACE_EMBED_MAGIC, 8) != 0 ||
	    wfemb_get_le32(buf + 8) != WFFACE_EMBED_VERSION ||
	    wfemb_get_le32(buf + 12) != WFFACE_EMBED_DIM) {
		return false;
	}
	if (wfemb_get_le32(buf + len - 4u) != wfemb_crc32(buf, len - 4u)) {
		return false;
	}
	float tmp[WFFACE_EMBED_DIM];
	memcpy(tmp, buf + WFFACE_EMBED_BLOB_HEADER, sizeof(tmp));
	float norm2 = 0.0f;
	for (uint32_t i = 0; i < WFFACE_EMBED_DIM; i++) {
		if (!isfinite(tmp[i])) {
			return false;
		}
		norm2 += tmp[i] * tmp[i];
	}
	if (norm2 < 0.25f || norm2 > 4.0f) {
		return false;
	}
	memcpy(out, tmp, sizeof(tmp));
	return true;
}

/* ---- Apple Vision VNCreateFaceprintRequest (ANFR) 128-dim CNN codec ----- */
#define WFFACE_ANFR_MAGIC           "WFANFR1\0"
#define WFFACE_ANFR_VERSION         1u
#define WFFACE_ANFR_MIN_DIM         32u
#define WFFACE_ANFR_MAX_DIM         512u
#define WFFACE_ANFR_BLOB_HEADER     24u
/* Calibrated on assets/fixtures/faceid across poses, tilts & 0.5x dark:
 * same-person Euclidean L2 0.073..0.191 (0.33..0.52 across ISP-tap -> direct-RAW10
 * lockscreen capture) vs impostor 0.883..0.957. */
#define WFFACE_ANFR_THRESHOLD       0.560f

static inline size_t
wfface_anfr_blob_size(uint32_t dim)
{
	return WFFACE_ANFR_BLOB_HEADER + (size_t)dim * sizeof(float) + 4u;
}

static inline float
wfface_anfr_distance(const float *a, const float *b, uint32_t dim)
{
	if (a == NULL || b == NULL || dim < WFFACE_ANFR_MIN_DIM || dim > WFFACE_ANFR_MAX_DIM) {
		return 2.0f;
	}
	double sum2 = 0.0;
	for (uint32_t i = 0; i < dim; i++) {
		double d = (double)a[i] - (double)b[i];
		sum2 += d * d;
	}
	return (float)sqrt(sum2);
}

static inline size_t
wfface_anfr_blob_encode(uint64_t revision, const float *vec, uint32_t dim,
    uint8_t *out, size_t out_cap)
{
	if (vec == NULL || out == NULL || dim < WFFACE_ANFR_MIN_DIM || dim > WFFACE_ANFR_MAX_DIM) {
		return 0u;
	}
	size_t total = wfface_anfr_blob_size(dim);
	if (out_cap < total) {
		return 0u;
	}
	float norm2 = 0.0f;
	for (uint32_t i = 0; i < dim; i++) {
		if (!isfinite(vec[i])) {
			return 0u;
		}
		norm2 += vec[i] * vec[i];
	}
	if (norm2 < 0.25f || norm2 > 4.0f) {
		return 0u;
	}
	memset(out, 0, total);
	memcpy(out, WFFACE_ANFR_MAGIC, 8);
	wfemb_put_le32(out + 8, WFFACE_ANFR_VERSION);
	wfemb_put_le32(out + 12, dim);
	wfemb_put_le32(out + 16, (uint32_t)(revision & 0xffffffffu));
	wfemb_put_le32(out + 20, (uint32_t)(revision >> 32));
	memcpy(out + WFFACE_ANFR_BLOB_HEADER, vec, (size_t)dim * sizeof(float));
	uint32_t crc = wfemb_crc32(out, total - 4u);
	wfemb_put_le32(out + total - 4u, crc);
	return total;
}

static inline bool
wfface_anfr_blob_decode(const uint8_t *buf, size_t len, uint64_t *revision_out,
    float *vec_out, uint32_t max_dim, uint32_t *dim_out)
{
	if (buf == NULL || vec_out == NULL || len < WFFACE_ANFR_BLOB_HEADER + 4u) {
		return false;
	}
	if (memcmp(buf, WFFACE_ANFR_MAGIC, 8) != 0 ||
	    wfemb_get_le32(buf + 8) != WFFACE_ANFR_VERSION) {
		return false;
	}
	uint32_t dim = wfemb_get_le32(buf + 12);
	if (dim < WFFACE_ANFR_MIN_DIM || dim > WFFACE_ANFR_MAX_DIM || dim > max_dim) {
		return false;
	}
	size_t want = wfface_anfr_blob_size(dim);
	if (len != want) {
		return false;
	}
	if (wfemb_get_le32(buf + len - 4u) != wfemb_crc32(buf, len - 4u)) {
		return false;
	}
	uint64_t rev = (uint64_t)wfemb_get_le32(buf + 16) |
	    ((uint64_t)wfemb_get_le32(buf + 20) << 32);
	float tmp[WFFACE_ANFR_MAX_DIM];
	memcpy(tmp, buf + WFFACE_ANFR_BLOB_HEADER, (size_t)dim * sizeof(float));
	float norm2 = 0.0f;
	for (uint32_t i = 0; i < dim; i++) {
		if (!isfinite(tmp[i])) {
			return false;
		}
		norm2 += tmp[i] * tmp[i];
	}
	if (norm2 < 0.25f || norm2 > 4.0f) {
		return false;
	}
	memcpy(vec_out, tmp, (size_t)dim * sizeof(float));
	if (revision_out != NULL) {
		*revision_out = rev;
	}
	if (dim_out != NULL) {
		*dim_out = dim;
	}
	return true;
}

#ifdef __cplusplus
}
#endif

#endif /* WAFFLE_FACE_EMBED_H */
